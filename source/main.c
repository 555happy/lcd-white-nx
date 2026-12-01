#include <switch.h>
#include <sysclk/apm.h>
#include <sysclk/ipc.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MS(n) ((u64)(n) * 1000000)
#define POLICY_ERROR MAKERESULT(Module_Libnx, LibnxError_BadInput)
#define LOG_PATH "sdmc:/switch/lcd-white-nx.log"

enum { CLOCKS = SysClkModule_EnumMax, RATE_CAP = 64 };
static const PcvModule modules[CLOCKS] = { PcvModule_CpuBus, PcvModule_GPU, PcvModule_EMC };
static const char *names[CLOCKS] = { "CPU", "GPU", "RAM" };
/* sys-clk's CPU floor, a stock APM GPU point, and sys-clk's RAM floor above 204 MHz. */
static const u32 floors[CLOCKS] = { 612000000, 76800000, 665600000 };

typedef struct {
    ClkrstSession session;
    u32 rates[RATE_CAP], count, initial, target, override;
    bool changed, override_observed;
} Clock;

typedef struct {
    float setting, applied;
    bool auto_brightness, dimming, sleep_disabled;
    LblBacklightSwitchStatus backlight;
} Display;

typedef struct {
    u32 apm_config;
    PsmChargerType charger;
    u8 operation;
} Environment;

static Clock clocks[CLOCKS];
static Display saved;
static Environment baseline, current;
static SysClkContext sys_baseline;
static Service sysclk;
static Service omm;
static Framebuffer fb;
static FILE *logfile;
static bool modern, clock_service, lbl_ready, psm_ready, exit_locked;
static bool frame_ready, auto_changed, dim_changed, brightness_changed, sleep_changed;
static bool use_sysclk;
static bool dock_policy_changed;

enum { OmmGetOperationMode = 0, OmmSetOperationModePolicy = 10,
       OmmPolicyAuto = 0, OmmPolicyHandheld = 1 };

static void log_line(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(logfile, format, args);
    va_end(args);
    fputc('\n', logfile);
    fflush(logfile);
}

static Result report(const char *step, Result rc)
{
    if (R_FAILED(rc))
        log_line("ERROR %s rc=0x%08x (%u-%04u)", step, rc, R_MODULE(rc) + 2000, R_DESCRIPTION(rc));
    return rc;
}

#define CHECK(expr) do { Result check_rc = (expr); if (R_FAILED(check_rc)) return report(#expr, check_rc); } while (0)
#define REQUIRE(condition, text) do { if (!(condition)) return report(text, POLICY_ERROR); } while (0)
#define RESTORE(expr) do { if (R_FAILED(report(#expr, (expr)))) ok = false; } while (0)

static u64 now_ns(void)
{
    return armTicksToNs(armGetSystemTick());
}

static Result service_present(const char *port, bool *present)
{
    SmServiceName name = smEncodeName(port);
    u8 found = 0;
    /* Atmosphere SM HasService. GetService can defer indefinitely for an absent port. */
    CHECK(tipcDispatchInOut(smGetServiceSessionTipc(), 65100, name, found));
    *present = found != 0;
    return 0;
}

static Result context(SysClkContext *out)
{
    return serviceDispatchOut(&sysclk, SysClkIpcCmd_GetCurrentContext, *out);
}

static Result set_override(unsigned i, u32 hz)
{
    SysClkIpc_SetOverride_Args args = { .module = i, .hz = hz };
    return serviceDispatchIn(&sysclk, SysClkIpcCmd_SetOverride, args);
}

static Result get_rate(unsigned i, u32 *hz)
{
    return modern ? clkrstGetClockRate(&clocks[i].session, hz) : pcvGetClockRate(modules[i], hz);
}

static Result set_rate(unsigned i, u32 hz)
{
    return modern ? clkrstSetClockRate(&clocks[i].session, hz) : pcvSetClockRate(modules[i], hz);
}

static bool listed(const Clock *clock, u32 hz)
{
    for (u32 i = 0; i < clock->count; ++i)
        if (clock->rates[i] == hz)
            return true;
    return false;
}

static Result read_environment(Environment *env)
{
    CHECK(appletGetCurrentPerformanceConfiguration(&env->apm_config));
    CHECK(psmGetChargerType(&env->charger));
    Service *getter = appletGetServiceSession_CommonStateGetter();
    serviceAssumeDomain(getter);
    CHECK(serviceDispatchOut(getter, 5, env->operation));
    return 0;
}

static Result read_focus(u8 *focus)
{
    /* ICommonStateGetter::GetCurrentFocusState, as used by libnx's message handler. */
    Service *getter = appletGetServiceSession_CommonStateGetter();
    serviceAssumeDomain(getter);
    return serviceDispatchOut(getter, 9, *focus);
}

static bool same_environment(const Environment *a, const Environment *b)
{
    return a->apm_config == b->apm_config && a->charger == b->charger && a->operation == b->operation;
}

static Result setup_clocks(void)
{
    bool present;
    CHECK(service_present(SYSCLK_IPC_SERVICE_NAME, &present));
    use_sysclk = present;
    modern = hosversionAtLeast(8, 0, 0);

    const char *clock_port = modern ? "clkrst" : "pcv";
    bool found;
    CHECK(service_present(clock_port, &found));
    REQUIRE(found, "clock service unavailable");
    CHECK(modern ? clkrstInitialize() : pcvInitialize());
    clock_service = true;

    if (use_sysclk) {
        char version[64] = {0};
        u32 api = 0;
        CHECK(smGetService(&sysclk, SYSCLK_IPC_SERVICE_NAME));
        CHECK(serviceDispatchOut(&sysclk, SysClkIpcCmd_GetApiVersion, api));
        log_line("sys-clk API=%u", api);
        REQUIRE(api == SYSCLK_IPC_API_VERSION, "unsupported sys-clk IPC");
        CHECK(serviceDispatch(&sysclk, SysClkIpcCmd_GetVersionString,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
            .buffers = {{ version, sizeof(version) }}));
        log_line("sys-clk version=%.*s", (int)sizeof(version), version);
        CHECK(context(&sys_baseline));
        REQUIRE(sys_baseline.enabled, "sys-clk present but disabled");
    }

    log_line("clock control=%s readback=%s", use_sysclk ? "sys-clk" : clock_port, clock_port);
    for (unsigned i = 0; i < CLOCKS; ++i) {
        Clock *clock = &clocks[i];
        if (modern) {
            PcvModuleId id;
            CHECK(pcvGetModuleId(&id, modules[i]));
            CHECK(clkrstOpenSession(&clock->session, id, 3));
        }
        CHECK(get_rate(i, &clock->initial));
        REQUIRE(clock->initial != 0, "clock baseline is zero");
        if (use_sysclk) {
            SysClkIpc_GetFreqList_Args args = { .module = i, .maxCount = SYSCLK_FREQ_LIST_MAX };
            CHECK(serviceDispatchInOut(&sysclk, SysClkIpcCmd_GetFreqList, args, clock->count,
                .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
                .buffers = {{ clock->rates, SYSCLK_FREQ_LIST_MAX * sizeof(u32) }}));
            REQUIRE(clock->count <= SYSCLK_FREQ_LIST_MAX, "invalid sys-clk list count");
            clock->override = sys_baseline.overrideFreqs[i];
        } else {
            PcvClockRatesListType type;
            s32 count;
            CHECK(modern
                ? clkrstGetPossibleClockRates(&clock->session, clock->rates, RATE_CAP, &type, &count)
                : pcvGetPossibleClockRates(modules[i], clock->rates, RATE_CAP, &type, &count));
            REQUIRE(type == PcvClockRatesListType_Discrete && count > 0 && count <= RATE_CAP,
                    "unsupported direct clock table");
            clock->count = count;
        }
        for (u32 j = 0; j < clock->count; ++j) {
            u32 hz = clock->rates[j];
            if (hz >= floors[i] && hz <= clock->initial && (!clock->target || hz < clock->target))
                clock->target = hz;
        }
        /* A clock already below the policy floor is never raised. */
        if (!clock->target && clock->initial < floors[i] && listed(clock, clock->initial))
            clock->target = clock->initial;

        log_line("%s baseline=%u target=%u override=%u", names[i], clock->initial, clock->target, clock->override);
        fputs("  supported Hz:", logfile);
        for (u32 j = 0; j < clock->count; ++j)
            fprintf(logfile, " %u", clock->rates[j]);
        fputc('\n', logfile);
        fflush(logfile);
        REQUIRE(clock->target != 0, "no supported low clock at or below baseline");
        if (!use_sysclk || !clock->override)
            REQUIRE(listed(clock, clock->initial), "baseline rate unavailable for verified rollback");
    }
    return 0;
}

static Result read_display(Display *value)
{
    CHECK(lblGetCurrentBrightnessSetting(&value->setting));
    CHECK(lblGetBrightnessSettingAppliedToBacklight(&value->applied));
    CHECK(lblIsAutoBrightnessControlEnabled(&value->auto_brightness));
    CHECK(lblIsDimmingEnabled(&value->dimming));
    CHECK(lblGetBacklightSwitchStatus(&value->backlight));
    CHECK(appletIsAutoSleepDisabled(&value->sleep_disabled));
    return 0;
}

static bool near(float a, float b)
{
    return fabsf(a - b) <= 0.0005f;
}

static Result manage_display(void)
{
    Display value;
    CHECK(read_display(&value));
    REQUIRE(value.backlight == LblBacklightSwitchStatus_Enabled, "backlight is not on");
    if (value.auto_brightness || value.dimming || !value.sleep_disabled ||
        !near(value.setting, 1.0f) || !near(value.applied, 1.0f)) {
        if (value.auto_brightness) {
            auto_changed = true;
            CHECK(lblDisableAutoBrightnessControl());
        }
        if (value.dimming) {
            dim_changed = true;
            CHECK(lblDisableDimming());
        }
        if (!value.sleep_disabled) {
            sleep_changed = true;
            CHECK(appletSetAutoSleepDisabled(true));
        }
        if (!near(value.setting, 1.0f) || !near(value.applied, 1.0f)) {
            brightness_changed = true;
            CHECK(lblSetCurrentBrightnessSetting(1.0f));
            CHECK(lblApplyCurrentBrightnessSettingToBacklight());
        }
        CHECK(read_display(&value));
    }
    REQUIRE(value.backlight == LblBacklightSwitchStatus_Enabled && near(value.applied, 1.0f) &&
            near(value.setting, 1.0f) && !value.auto_brightness && !value.dimming &&
            value.sleep_disabled, "maximum brightness, dimming or sleep readback mismatch");
    return 0;
}

static Result draw_white(void)
{
    s32 slot;
    NvMultiFence fence;
    CHECK(nwindowDequeueBuffer(fb.win, &slot, &fence));
    REQUIRE(slot >= 0 && (u32)slot < fb.num_fbs, "invalid framebuffer slot");
    Result rc = nvMultiFenceWait(&fence, 500000);
    if (R_FAILED(rc)) {
        report("nwindowCancelBuffer", nwindowCancelBuffer(fb.win, slot, &fence));
        return report("framebuffer fence wait", rc);
    }
    /* Every channel and all padding are 0xff, so block-linear ordering is immaterial. */
    void *pixels = (u8 *)fb.buf + (u32)slot * fb.fb_size;
    memset(pixels, 0xff, fb.fb_size);
    armDCacheFlush(pixels, fb.fb_size);
    CHECK(nwindowQueueBuffer(fb.win, slot, NULL));
    return 0;
}

static Result update_clocks(bool *settled, bool detail)
{
    bool present;
    CHECK(service_present(SYSCLK_IPC_SERVICE_NAME, &present));
    REQUIRE(present == use_sysclk, "sys-clk presence changed");
    SysClkContext ctx = {0};
    if (use_sysclk) {
        CHECK(context(&ctx));
        REQUIRE(ctx.enabled, "sys-clk was disabled");
    }
    *settled = true;
    for (unsigned i = 0; i < CLOCKS; ++i) {
        Clock *clock = &clocks[i];
        u32 hz;
        CHECK(get_rate(i, &hz));
        if (detail)
            log_line("%s service=%u daemon=%u physical=%u override=%u", names[i], hz,
                     ctx.freqs[i], ctx.realFreqs[i], ctx.overrideFreqs[i]);
        if (use_sysclk) {
            if (ctx.overrideFreqs[i] == clock->target)
                clock->override_observed = true;
            REQUIRE(!clock->override_observed || ctx.overrideFreqs[i] == clock->target,
                    "sys-clk override changed externally");
            /* Upstream retains the last GPU counter reading while the GPU is gated. */
            u32 tolerance = clock->target / 100;
            bool physical_over = i != SysClkModule_GPU &&
                ctx.realFreqs[i] > clock->target + tolerance;
            if (ctx.overrideFreqs[i] != clock->target || hz != clock->target ||
                ctx.freqs[i] != clock->target || physical_over) {
                if (!detail)
                    log_line("%s mismatch service=%u daemon=%u physical=%u override=%u", names[i],
                             hz, ctx.freqs[i], ctx.realFreqs[i], ctx.overrideFreqs[i]);
                *settled = false;
            }
            continue;
        }
        if (hz == clock->target)
            continue;
        if (!hz || hz < clock->target) {
            *settled = false;
            continue;
        }

        REQUIRE(listed(clock, hz), "OS rate missing from direct rollback table");
        if (!same_environment(&current, &baseline))
            log_line("%s observed OS/context rate reset to %u", names[i], hz);
        clock->changed = true;
        CHECK(set_rate(i, clock->target));
        u32 verified;
        CHECK(get_rate(i, &verified));
        log_line("%s direct write %u -> %u, readback=%u", names[i], hz, clock->target, verified);
        REQUIRE(verified == clock->target, "direct clock write/readback mismatch");
    }
    return 0;
}

static bool restore_display(void)
{
    bool ok = true;
    if (sleep_changed) {
        RESTORE(appletSetAutoSleepDisabled(saved.sleep_disabled));
        bool disabled;
        RESTORE(appletIsAutoSleepDisabled(&disabled) ?: (disabled == saved.sleep_disabled ? 0 : POLICY_ERROR));
    }
    if (brightness_changed || auto_changed || dim_changed) {
        RESTORE(lblSetCurrentBrightnessSetting(saved.applied));
        RESTORE(lblApplyCurrentBrightnessSettingToBacklight());
        float applied;
        RESTORE(lblGetBrightnessSettingAppliedToBacklight(&applied) ?: (near(applied, saved.applied) ? 0 : POLICY_ERROR));
        RESTORE(lblSetCurrentBrightnessSetting(saved.setting));
    }
    if (dim_changed)
        RESTORE(saved.dimming ? lblEnableDimming() : lblDisableDimming());
    if (auto_changed)
        RESTORE(saved.auto_brightness ? lblEnableAutoBrightnessControl() : lblDisableAutoBrightnessControl());
    if (brightness_changed || auto_changed || dim_changed) {
        Display value;
        RESTORE(read_display(&value) ?: (near(value.setting, saved.setting) &&
            value.dimming == saved.dimming && value.auto_brightness == saved.auto_brightness ? 0 : POLICY_ERROR));
    }
    return ok;
}

static u32 stock_rate(u32 config, unsigned module)
{
    for (const SysClkApmConfiguration *row = sysclk_g_apm_configurations; row->id; ++row) {
        if (row->id == config) {
            const u32 rates[] = { row->cpu_hz, row->gpu_hz, row->mem_hz };
            return rates[module];
        }
    }
    return 0;
}

static Result restore_rate(unsigned i, u32 hz)
{
    CHECK(set_rate(i, hz));
    u32 readback;
    CHECK(get_rate(i, &readback));
    REQUIRE(readback == hz, "clock rollback readback mismatch");
    log_line("%s restored service rate=%u", names[i], readback);
    return 0;
}

static bool restore_clocks(void)
{
    bool needed = false;
    for (unsigned i = 0; i < CLOCKS; ++i)
        needed |= clocks[i].changed;
    if (!needed)
        return true;

    bool ok = true, present = false;
    if (R_FAILED(service_present(SYSCLK_IPC_SERVICE_NAME, &present)) || present != use_sysclk) {
        report("cannot safely restore clocks after sys-clk registration changed", POLICY_ERROR);
        return false;
    }
    if (!use_sysclk) {
        Environment end;
        if (R_FAILED(read_environment(&end)))
            return false;
        for (unsigned i = 0; i < CLOCKS; ++i) {
            Clock *clock = &clocks[i];
            if (!clock->changed)
                continue;
            u32 hz;
            if (R_FAILED(report("direct rollback read", get_rate(i, &hz)))) {
                ok = false;
                continue;
            }
            if (hz != clock->target) {
                log_line("%s rollback left external/OS rate=%u", names[i], hz);
                continue;
            }
            const u32 restore = end.apm_config == baseline.apm_config
                ? clock->initial : stock_rate(end.apm_config, i);
            if (restore && listed(clock, restore))
                RESTORE(restore_rate(i, restore));
            else
                RESTORE(POLICY_ERROR);
        }
        return ok;
    }

    SysClkContext ctx;
    bool have_context = R_SUCCEEDED(report("sys-clk pre-rollback context", context(&ctx)));
    /* Submit all restorations even if one fails, then wait for the daemon snapshot. */
    for (unsigned i = 0; i < CLOCKS; ++i) {
        Clock *clock = &clocks[i];
        if (!clock->changed)
            continue;
        if (have_context && ctx.overrideFreqs[i] != clock->target &&
            (clock->override_observed || ctx.overrideFreqs[i] != clock->override)) {
            log_line("%s rollback left external override=%u", names[i], ctx.overrideFreqs[i]);
            clock->changed = false;
            continue;
        }
        RESTORE(set_override(i, clock->override));
    }

    u64 deadline = now_ns() + MS(7000);
    bool verified;
    do {
        if (R_FAILED(report("sys-clk rollback context", context(&ctx))))
            return false;
        verified = true;
        for (unsigned i = 0; i < CLOCKS; ++i)
            if (clocks[i].changed && ctx.overrideFreqs[i] != clocks[i].override)
                verified = false;
        if (verified)
            break;
        svcSleepThread(MS(200));
    } while (now_ns() < deadline);
    if (!verified) {
        report("sys-clk override rollback readback mismatch", POLICY_ERROR);
        return false;
    }
    log_line("sys-clk overrides restored");
    /* Upstream Tick does not reset the clock when override and title target are both zero. */
    Environment end;
    if (R_FAILED(read_environment(&end)))
        return false;
    for (unsigned i = 0; i < CLOCKS; ++i) {
        Clock *clock = &clocks[i];
        if (!clock->changed || clock->override || clock->initial == clock->target)
            continue;
        u32 hz;
        if (R_FAILED(report("sys-clk rate rollback read", get_rate(i, &hz)))) {
            ok = false;
            continue;
        }
        if (hz != clock->target)
            continue;
        if (ctx.applicationId == sys_baseline.applicationId && ctx.profile == sys_baseline.profile &&
            end.apm_config == baseline.apm_config && ctx.enabled) {
            RESTORE(restore_rate(i, clock->initial));
        } else {
            RESTORE(report("cleared override but prior clock is unsafe in the new context", POLICY_ERROR));
        }
    }
    return ok;
}

static bool poll_events(bool *redraw)
{
    u32 message;
    while (R_SUCCEEDED(appletGetMessage(&message))) {
        if (!appletProcessMessage(message))
            return false;
        if (message == AppletMessage_Resume || message == AppletMessage_OperationModeChanged)
            *redraw = true;
        if (message == AppletMessage_FocusStateChanged) {
            if (appletGetFocusState() != AppletFocusState_InFocus)
                return false;
            *redraw = true;
        }
    }
    return true;
}

static Result prepare_docked_display(bool *cancelled)
{
    REQUIRE(!dock_policy_changed, "docked mode returned despite handheld policy");
    bool available;
    CHECK(service_present("omm", &available));
    REQUIRE(available, "OMM service unavailable");
    CHECK(smGetService(&omm, "omm"));

    u8 policy = OmmPolicyHandheld;
    CHECK(serviceDispatchIn(&omm, OmmSetOperationModePolicy, policy));
    dock_policy_changed = true;
    log_line("OMM handheld policy requested while docked");

    const u64 deadline = now_ns() + MS(5000);
    do {
        bool redraw = false;
        if (!poll_events(&redraw)) {
            *cancelled = true;
            return 0;
        }
        u8 mode;
        CHECK(serviceDispatchOut(&omm, OmmGetOperationMode, mode));
        if (mode == AppletOperationMode_Handheld) {
            Environment observed;
            LblBacklightSwitchStatus backlight;
            CHECK(read_environment(&observed));
            CHECK(lblGetBacklightSwitchStatus(&backlight));
            if (observed.operation == AppletOperationMode_Handheld &&
                backlight == LblBacklightSwitchStatus_Enabled &&
                (observed.charger == PsmChargerType_EnoughPower ||
                 observed.charger == PsmChargerType_LowPower)) {
                log_line("Docked start: OMM and AM report handheld, LBL on, PSM charger=%u",
                         observed.charger);
                return 0;
            }
        }
        svcSleepThread(MS(100));
    } while (now_ns() < deadline);
    return report("docked handheld mode, backlight or charging verification timed out", POLICY_ERROR);
}

static Result restore_dock_policy(void)
{
    if (!dock_policy_changed)
        return 0;
    u8 policy = OmmPolicyAuto;
    CHECK(serviceDispatchIn(&omm, OmmSetOperationModePolicy, policy));
    log_line("OMM accepted restore to Auto");
    return 0;
}

static Result run(void)
{
    u32 hos = hosversionGet();
    u64 program_id = 0, atmosphere = 0, hardware = UINT64_MAX;
    log_line("LCD White NX 1.0.0 HOS=%u.%u.%u libnx=%s loader=%.*s",
        HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos), BUILD_LIBNX,
        (int)(envGetLoaderInfoSize() < 128 ? envGetLoaderInfoSize() : 128),
        envGetLoaderInfo() ? envGetLoaderInfo() : "");
    REQUIRE(hosversionIsAtmosphere() && hosversionAtLeast(7, 0, 0), "requires Atmosphere and HOS 7.0.0+");
    CHECK(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    REQUIRE(appletGetAppletType() == AppletType_LibraryApplet && program_id == 0x010000000000100DULL,
            "launch via Album in LibraryApplet mode");
    Result spl_rc = splInitialize();
    if (R_SUCCEEDED(spl_rc)) {
        report("Atmosphere version query", splGetConfig((SplConfigItem)65000, &atmosphere));
        report("hardware query", splGetConfig(SplConfigItem_HardwareType, &hardware));
        splExit();
    } else {
        report("splInitialize (optional version diagnostics)", spl_rc);
    }
    log_line("Atmosphere=%u.%u.%u Exosphere=0x%016llx hardware=%llu",
        (u8)(atmosphere >> 56), (u8)(atmosphere >> 48), (u8)(atmosphere >> 40),
        (unsigned long long)atmosphere, (unsigned long long)hardware);
    bool available;
    CHECK(service_present("psm", &available));
    REQUIRE(available, "psm service unavailable");
    CHECK(psmInitialize());
    psm_ready = true;
    CHECK(service_present("lbl", &available));
    REQUIRE(available, "lbl service unavailable");
    CHECK(lblInitialize());
    lbl_ready = true;
    CHECK(appletLockExit());
    exit_locked = true;

    bool cancelled = false;
    CHECK(read_environment(&baseline));
    if (baseline.operation == AppletOperationMode_Console) {
        CHECK(prepare_docked_display(&cancelled));
        if (cancelled)
            return 0;
        CHECK(read_environment(&baseline));
    }
    current = baseline;
    REQUIRE(baseline.operation == AppletOperationMode_Handheld, "requires handheld LCD");
    CHECK(read_display(&saved));
    REQUIRE(isfinite(saved.setting) && isfinite(saved.applied) && saved.setting >= 0.0f &&
            saved.setting <= 1.0f && saved.applied >= 0.0f && saved.applied <= 1.0f,
            "invalid brightness baseline");
    log_line("baseline APM=0x%08x charger=%u setting=%.4f applied=%.4f auto=%u dim=%u sleep_disabled=%u",
        baseline.apm_config, baseline.charger, saved.setting, saved.applied,
        saved.auto_brightness, saved.dimming, saved.sleep_disabled);

    CHECK(setup_clocks());
    NWindow *window = nwindowGetDefault();
    REQUIRE(window != NULL, "missing display window");
    CHECK(framebufferCreate(&fb, window, 1280, 720, PIXEL_FORMAT_RGBA_8888, 2));
    frame_ready = true;

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    bool redraw = false;
    if (!poll_events(&redraw))
        return 0;
    u8 focus;
    CHECK(read_focus(&focus));
    if (focus != AppletFocusState_InFocus) {
        log_line("Applet out of focus before activation: %u", focus);
        return 0;
    }
    CHECK(read_environment(&current));
    REQUIRE(same_environment(&current, &baseline), "power or APM context changed during startup");

    CHECK(draw_white());
    CHECK(appletReportUserIsActive());
    CHECK(manage_display());
    if (use_sysclk) {
        SysClkContext ctx;
        CHECK(context(&ctx));
        REQUIRE(ctx.enabled && ctx.applicationId == sys_baseline.applicationId &&
            ctx.profile == sys_baseline.profile &&
            !memcmp(ctx.overrideFreqs, sys_baseline.overrideFreqs, sizeof(ctx.overrideFreqs)),
            "sys-clk context changed during startup");
        for (unsigned i = 0; i < CLOCKS; ++i) {
            if (clocks[i].override != clocks[i].target) {
                clocks[i].changed = true;
                CHECK(set_override(i, clocks[i].target));
            }
        }
    }

    u64 next_monitor = 0, next_activity = now_ns() + MS(15000), held_since = 0;
    u64 settle_deadline = now_ns() + MS(8000);
    bool active = false;
    redraw = false;
    while (poll_events(&redraw)) {
        const u64 now = now_ns();
        padUpdate(&pad);
        if (padGetButtons(&pad) & HidNpadButton_Plus) {
            if (!held_since)
                held_since = now;
            if (now - held_since >= MS(1500)) {
                log_line("Plus held; exiting");
                return 0;
            }
        } else {
            held_since = 0;
        }

        if (redraw || now >= next_monitor) {
            CHECK(read_focus(&focus));
            if (focus != AppletFocusState_InFocus) {
                log_line("Applet lost focus: %u", focus);
                return 0;
            }
            Environment next;
            CHECK(read_environment(&next));
            if (next.operation == AppletOperationMode_Console) {
                CHECK(prepare_docked_display(&cancelled));
                if (cancelled)
                    return 0;
                CHECK(read_environment(&next));
                redraw = true;
            }
            REQUIRE(next.operation == AppletOperationMode_Handheld, "handheld mode ended");
            bool changed = !same_environment(&current, &next);
            if (changed) {
                log_line("environment APM=0x%08x charger=%u", next.apm_config, next.charger);
                current = next;
                settle_deadline = now + MS(8000);
            }
            if (redraw)
                CHECK(draw_white());
            CHECK(manage_display());
            bool settled;
            CHECK(update_clocks(&settled, !active || changed));
            if (settled) {
                if (!active)
                    log_line("ACTIVE: display and all requested service rates verified");
                active = true;
                settle_deadline = 0;
            } else {
                if (!settle_deadline)
                    settle_deadline = now + MS(8000);
                REQUIRE(now < settle_deadline, "clock/override verification timed out");
            }
            redraw = false;
            next_monitor = now + (settled ? MS(5000) : MS(1000));
        }
        if (now >= next_activity) {
            CHECK(appletReportUserIsActive());
            next_activity = now + MS(15000);
        }
        svcSleepThread(MS(100));
    }
    log_line("Applet exit request or focus loss");
    return 0;
}

int main(void)
{
    logfile = fopen(LOG_PATH, "a");
    if (!logfile) {
        /* On-screen text would be ambiguous with the white workload. Report before any changes. */
        fatalThrow(POLICY_ERROR);
    }
    log_line("\n--- LCD White NX session ---");
    Result rc = run();
    bool display_ok = restore_display();
    bool clocks_ok = restore_clocks();
    if (frame_ready)
        framebufferClose(&fb);
    bool dock_ok = R_SUCCEEDED(restore_dock_policy());
    serviceClose(&omm);
    if (clock_service) {
        if (modern) {
            for (unsigned i = 0; i < CLOCKS; ++i)
                clkrstCloseSession(&clocks[i].session);
            clkrstExit();
        } else {
            pcvExit();
        }
    }
    serviceClose(&sysclk);
    if (lbl_ready)
        lblExit();
    if (psm_ready)
        psmExit();

    log_line("END run=0x%08x display_rollback=%s clock_rollback=%s dock_rollback=%s", rc,
        display_ok ? "ok" : "failed", clocks_ok ? "ok" : "failed", dock_ok ? "ok" : "failed");
    if (exit_locked && R_FAILED(report("appletUnlockExit", appletUnlockExit())) && R_SUCCEEDED(rc))
        rc = POLICY_ERROR;
    fclose(logfile);
    return (R_FAILED(rc) || !display_ok || !clocks_ok || !dock_ok) ? 1 : 0;
}
