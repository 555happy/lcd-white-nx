# LCD White

Atmosphère の Album 経由で起動し、携帯モードの画面に純白を全画面表示する Switch Homebrew。ファイルは `lcd-white.nro` 1 本。SD カードの `/switch/lcd-white.nro` に置き、Album から起動する。終了は **＋を約1.5秒長押し**。

ログは SD カードの `/switch/lcd-white.log` に追記する。`ACTIVE` は初回の輝度・抑止状態・クロックのサービス読み戻しが成立した記録。`ERROR` と末尾の `END` で運転中の異常と復元結果を確認できる。ログを開けない場合は状態を変更する前に OS のエラー画面を出す。libnx の NRO 終了処理は main の戻り値を hbloader に伝えないため、診断はログを基準とする。

## 純正ドックでの動作（1.0.0、実機未検証）

電源を接続した純正ドックにSwitchを挿した状態で、Albumから起動できる。起動時または実行中にTVモードを検知すると、HOSの `omm` に携帯モードのポリシーを要求する。OMMとAMの両方が携帯モード、LBLがバックライトOn、PSMが対応する外部電源を報告した場合に白点灯へ進む。PSMの値は給電元の区分で、充電電流の測定値ではない。各条件が約5秒以内に揃わない場合はログに記録して終了する。切り替えに成功した場合、実行中のHDMI出力は携帯モードへの切り替えに伴い止まる想定。

OMMのポリシー変更はシステム全体に作用する。変更前のポリシーを取得する上流APIは確認できていない。純正ドックの標準動作（Auto）を使用している前提で、変更した場合は輝度・クロックの復元後にAutoを要求する。ログの `dock_rollback=ok` は、変更不要だったかAuto要求が成功したことを示す。TV出力が実際に復帰したことは確認していない。強制終了や電源断ではAutoへの復元処理を保証できない。

ビルドに使うlibnx 4.12.0にOMMラッパーがないため、確認した上流実装と同じCMIF 0（モード取得）と10（ポリシー設定）を使用する。実機で確認が必要なのは、Albumからのサービス取得・設定権限、ドック給電を維持した液晶の実点灯、実行中の挿し込み、終了後のTV出力復帰。 [上流のOMM実装](https://github.com/switchbrew/libnx/blob/34f912a264724258699fe18b3751c26e62dec9bc/nx/source/services/omm.c) · [ポリシー定義](https://github.com/switchbrew/libnx/blob/34f912a264724258699fe18b3751c26e62dec9bc/nx/include/switch/services/omm.h)

## 調査結果と実装

| 項目 | 確認した経路と実装上の判断 |
|---|---|
| 起動・権限 | Atmosphère の標準設定は Album のプログラム ID `010000000000100D` を hbl の対象にする。nx-hbloader の NPDM はサービスアクセスを `*` とし、NRO に LibraryApplet 種別と HOS 情報を渡す。NRO は起動時に Album の ID と LibraryApplet 種別を両方確認する。NPDM 上の許可に加え、各サービスの取得・コマンド結果を確認する。 |
| HOS・ツールチェーン | 実機の版は参照チャットから特定できなかった。ログに HOS・Atmosphère（SPL 65000 が応答する場合）・hbloader の識別文字列・ハードウェア ID・取得できた sys-clk の版を記録する。ビルドは libnx 4.12.0、devkitA64 r30（GCC 16.1.0）、switch-tools 1.13.1。HOS 7.0.0 以降の API を対象とし、Atmosphère SM の HasService が利用できる構成が必要。旧版での起動互換性は実機未検証。 |
| 直接クロック制御 | HOS 8.0.0 以降は `clkrst` の各モジュールセッションに対して GetPossibleClockRates / GetClockRate / SetClockRate。HOS 7 系は `pcv` の対応コマンドを使用する。CPU は CpuBus、GPU は GPU、RAM は EMC。AM の現在の APM 構成 ID と PSM の給電区分を読み、APM のパフォーマンス構成やモードを変更するコマンドは使わない。 |
| sys-clk | 公開版 2.0.2 の IPC v4。Atmosphère SM の TIPC 65100（HasService）を使って `sys:clk` の有無を照会する。sys-clk が有効なら IPC 0 / 1 / 2 / 8 / 11 で API 版・版文字列・コンテキスト・override 設定・周波数一覧を扱う。非対応 IPC や停止設定のデーモンを検出した場合は異常終了する。既存の override（0 を含む）を保存し、daemon のコンテキストと独立したクロックサービス読み戻しを確認する。 |
| 周波数選定 | 実機が返す離散リストから、動作中の周波数以下で CPU 612 MHz、GPU 76.8 MHz、RAM 665.6 MHz の各下限を満たす最も低い点を選ぶ。下限は sys-clk の CPU フィルタ、定格 APM 表にある GPU 点、sys-clk の RAM フィルタで 204 MHz を除いた最初の点に由来する。開始時点で下限未満なら、対応リストに載っている現在値を維持する。該当点や復元可能な値が取得できなければ停止する。この選定は動作安定性や消費電力最小値の実機測定による保証を含まない。 |
| OS による再設定 | sys-clk では有効状態・タイトル・給電プロファイルの変更時に定格へ戻した後、override を再評価する。プロファイルによる GPU 上限と最寄り周波数への丸めもデーモン側にある。直接経路では APM 構成・動作モード・充電区分とサービス値を監視し、対応リストにある上方への戻りに限り再適用する。低下した周波数を引き上げて追従する処理は行わない。sys-clk 経路では再適用をデーモンに任せ、読み戻しの不一致が続くと終了する。 |
| 確認の意味 | 両経路とも `clkrst/pcv` でサービスが返すクロックを確認する。sys-clk 経路は `realFreqs` もログに出し、CPU・RAM の測定値が目標を許容差 1% 超で上回る状態が継続すれば終了する。計測値の 0 は計測確認の成立を意味しない。GPU の物理値はゲート中に前回値が残る実装なので参考値。直接経路の物理クロックの独立計測は未実装。sys-clk の CPU・RAM 測定器は SoC レジスタを書き換えて測るため、本 NRO には組み込んでいない。 |
| 表示 | 純白 RGBA を通常の libnx Applet 画面にキュー投入し、継続描画は行わない。復帰・表示モード変更イベントを受けた場合に再提示する。LBL の手動設定を 1.0 にして適用し、設定値と適用値、バックライトの On 状態を取得する。LBL の自動輝度と減光を無効にし、AM の AutoSleepDisabled を設定・確認する。15秒ごとの ReportUserIsActive でアイドル検出も抑える。輝度はサービス適用値で、パネルの光学測定は未実施。 |
| 待機 | ＋長押しと Applet イベントは約100 msごとに確認してスレッドを休止。安定時の輝度・クロック・給電監視は約5秒ごと。設定待ちでは最大約8秒の範囲で約1秒ごとに再確認する。ファン・熱保護・電圧の設定には触れない。 |

### 復元の範囲

- ＋長押し、処理可能な終了要求、検知できたフォーカス喪失、および設定途中のエラーは共通の復元処理に進む。終了ロックは復元を妨げないために取得し、処理後に解除する。輝度は元の適用値を先に戻してから元の設定値を入れ、自動輝度・減光・自動スリープを元の状態にする。自動輝度や OS が最終適用値を再計算する場合がある。
- 直接経路では同じ APM 構成なら保存した周波数を復元する。構成が変わり、アプリの値が残っている場合は、上流定格表に現在の構成があり、機体のリストでも対応する場合に限り、その値を読み戻し付きで復元する。OS がすでに別の値に変更した場合はその値を維持する。
- sys-clk の override を 0 に戻しても、適用するタイトル設定が空なら Tick がクロックを直ちに戻さないケースがある。この場合、タイトル・給電プロファイル・APM 構成が開始時と同じで、アプリの周波数が残っているときだけ、直接サービスで開始時の周波数を復元する。構成変更後に安全な復元先を特定できない場合はログに記録する。override はデーモン全体に効く。IPC に排他や比較交換がないため、別クライアントとの同時変更には競合窓がある。
- HOME によってフォーカス喪失や終了要求を処理できれば復元する。HOME による即時中断、OS の強制終了、電源断、プロセスクラッシュ、IPC が戻らない場合は復元を保証できない。アプリは終了要求を処理できる間だけ復元を実行できる。強制中断後に sys-clk の override がデーモン側に残る可能性がある。

### 上流ソース

- [Atmosphère 1.12.2 の Album オーバーライド設定](https://github.com/Atmosphere-NX/Atmosphere/blob/1.12.2/config_templates/override_config.ini)・[SM HasService の定義](https://github.com/Atmosphere-NX/Atmosphere/blob/1.12.2/libraries/libstratosphere/include/stratosphere/sm/impl/sm_user_interface.hpp)・[Exosphere のバージョン取得](https://github.com/Atmosphere-NX/Atmosphere/blob/1.12.2/exosphere/program/source/smc/secmon_smc_info.cpp)
- [nx-hbloader v2.4.5 の NPDM](https://github.com/switchbrew/nx-hbloader/blob/82b95122c5ae8dc059bf23893ba7623c72c86773/hbl.json)・[NRO への環境引き渡し](https://github.com/switchbrew/nx-hbloader/blob/82b95122c5ae8dc059bf23893ba7623c72c86773/source/main.c)
- [libnx 4.12.0 clkrst](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/services/clkrst.c)・[pcv](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/services/pcv.c)・[APM](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/services/apm.c)・[Applet](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/services/applet.c)・[LBL](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/services/lbl.c)・[NRO 終了処理](https://github.com/switchbrew/libnx/blob/v4.12.0/nx/source/runtime/init.c)
- [sys-clk 2.0.2 IPC 定義](https://github.com/retronx-team/sys-clk/blob/2.0.2/common/include/sysclk/ipc.h)・[デーモンの IPC 実装](https://github.com/retronx-team/sys-clk/blob/2.0.2/sysmodule/src/ipc_service.cpp)・[クロック管理と設定条件](https://github.com/retronx-team/sys-clk/blob/2.0.2/sysmodule/src/clock_manager.cpp)・[APM と直接制御](https://github.com/retronx-team/sys-clk/blob/2.0.2/sysmodule/src/board.cpp)・[物理クロック計測](https://github.com/retronx-team/sys-clk/blob/2.0.2/sysmodule/lib/nxExt/src/t210.c)

## ビルドと検証

ソース ZIP を展開し、`source` の中で `make DEVKITPRO=/opt/devkitpro` を実行すると `build/lcd-white.nro` が生成される。ビルドの記録と起動ログの libnx 表記は同梱 Makefile が対象とする 4.12.0 用。sys-clk 由来のファイルには上流のライセンス表記を保持している。

実施済みは AArch64 向けビルド、警告のエラー扱い、NRO ヘッダー・セグメント・NACP の構造確認、配布 ZIP からの再ビルド。Switch 実機では、Album 起動、両クロック経路のアクセス権と維持、USB-C の抜き差し、輝度・減光・スリープ、HOME と＋長押し時の復元、数日間の安定性・消費電力・SoC 温度・液晶の変化を確認していない。
