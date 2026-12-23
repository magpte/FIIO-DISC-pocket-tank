# pocket-tank for FiiO SNOWSKY DISC

把 [mediacutlet/pocket-tank](https://github.com/mediacutlet/pocket-tank)（v0.4.5，ESP32-S3 上的 AI 养鱼）移植到 FiiO SNOWSKY DISC（君正 X2000，MIPS32 rel2 小端硬浮点，Linux，360×360 圆屏）。

核心玩法、渲染、UI 页面、成长/存档、LLM 推理全部沿用 upstream `common/` 原代码；新增的只有 `src/` 下的 DISC 平台层（显示、触摸、音频、电池、存档、LLM 线程、调试日志）和主循环。触摸用 upstream 真正的 `touch_port_ft3168.c`（`-DTOUCH_PORT_HOST=1`），画面按 `TANK_ROUND` 渲染后 180° 翻转并缩放到 360×360 交给 `/dev/fb0`。

## 目录

```
upstream/common/           pocket-tank 可移植核心（含 LLM：q4_model / word_tok / advisor_core）
upstream/firmware_main/    真实触摸端口 touch_port_ft3168.c、无网络桩 net_port_stub.c
upstream/model/            model_q4.bin、tokenizer.bin（本地 4-bit 顾问模型）
upstream/assets/           sounds.bin（音效包）
src/                       本移植的 DISC 平台层与主循环
  main.c                   主循环：启动、按键、页面、商店、设置、重置/清空、每 10 秒状态日志
  display_port.c           /dev/fb0 校验、466 RGB565 → 360 XRGB8888、180° 翻转、双缓冲翻页
  touch_evdev.c            读 cst816t 的 evdev，缩放到 360 网格
  esp_port.c               伪 CST9217 报告（喂给 upstream 触摸端口）、时钟、杂项桩
  audio_port.c             16 kHz 单声道混音 → 48 kHz 立体声 S32_LE，tinyalsa hw:0,3 + disc_hw 会话
  battery_port.c           disc_hw 电池读数、电压→电量曲线、充电状态
  persist_port.c           saves/ 原子写、storage.bin、frame/、blob
  advisor_llm.c            本地 LLM 后台线程 + 决策耗时统计
  app.c / log.c            app 目录、settings.kv、落盘调试日志
third_party/               DISC SDK 的 disc_hw 头/库与 tinyalsa 头/库
tools/                     辅助脚本（clang 语法检查、图标生成）
app.json  icon.png         DISC 应用清单与图标
```

## 构建（WSL2）

SDK 自带的 `toolchain/` 是 Linux x86_64 二进制，必须在 WSL2 里编译（Git Bash / MSYS2 不行）。本仓库默认在 `../sdk` 找 SDK（即 `E:/DISCWB/sdk` ↔ `/mnt/e/DISCWB/sdk`）。

```sh
cd /mnt/e/DISCWB/disc-pocket-tank     # 或 WSL 自己的文件系统里的副本，更快
sudo apt install -y make              # 只需一次
make                                  # 生成 build/pocket_tank
make package                          # 生成 TF 卡目录 build/tfcard/apps/pocket_tank/
```

SDK 不在 `../sdk` 时：`make SDK=/绝对路径/snowsky_disc_third_party_application package`。

工具链在 Windows 上解压过的两个坑（本机 `E:/DISCWB/sdk` 已就地修好）：

- 包装脚本带 CRLF，WSL 里报 `make: ../sdk/toolchain/bin/mips-linux-gnu-gcc: No such file or directory` 或 `execv: No such file or directory`。把 `sdk/toolchain/bin/mips-linux-gnu-*` 和 `sdk/toolchain/usr/mipsel-linux-gnu/bin/*` 转成 LF 即可。
- 缺宿主库 `libisl.so.19`，报 `cc1: error while loading shared libraries: libisl.so.19`。从 `archive.debian.org` 取 `libisl19_0.20-2_amd64.deb`，解出 `usr/lib/x86_64-linux-gnu/libisl.so.19` 放进 `sdk/toolchain/usr/lib/x86_64-linux-gnu/`。

`-Uunix`：upstream `progression.h` 有个参数叫 `unix`，GNU 模式 gcc 会把它当预定义宏展开，所以 Makefile 里带了 `-std=gnu11 -Uunix`。

产物为 MIPS32 rel2、小端、硬浮点、非 PIE，动态加载器 `/lib/ld-linux-mipsn8.so.1`，`rpath=$ORIGIN`。可这样核对：

```sh
../sdk/toolchain/bin/mips-linux-gnu-readelf -h -d build/pocket_tank | grep -E 'Class|Machine|Flags|NEEDED|RUNPATH'
```

`make package` 生成的 `build/tfcard/apps/pocket_tank/` 包含（卡是 FAT/exFAT，没有符号链接，库都按 SONAME 实文件名放）：

```
pocket_tank          可执行文件
libdisc_hw.so.1      SDK 硬件库
libtinyalsa.so.1     tinyalsa 运行库（即 libtinyalsa.so.1.1.1 改名）
app.json  icon.png   应用清单与图标
model_q4.bin  tokenizer.bin  sounds.bin
```

## 安装

1. 把整个 `pocket_tank/` 目录拷到 TF 卡根目录的 `apps/` 下（卡上最终是 `apps/pocket_tank/app.json`）。
2. 插卡开机，主界面进「文件浏览」→ `apps/pocket_tank/` → 点 `app.json` 确认安装。
3. 回主界面，滑到「口袋鱼缸」启动。卸载在「设置 → 应用管理」里，只移除记录，不删卡上文件。

首次启动会在卡上建 `saves/` 和 `logs/`，并跑一次首次设置（起名、选颜色）与模型加载，头几秒较慢，期间屏幕显示加载画面。

## 调试日志

第一版默认就把日志写到卡上，重启后仍在，方便事后拔卡看：

- 文件：`apps/pocket_tank/logs/pocket_tank.log`（追加写，每行 `fflush`；进程退出时 `fsync`）
- 轮转：超过 4 MB（默认，`log_max` 可调）时改名为 `pocket_tank.log.1` 并重新开头（只保留一代）
- 默认级别：`info`；可选 `error / warn / info / debug / none`
- 行格式：

```
2026-12-23 11:02:31.418 [I] [+   12.345] main: boot done (display ok)
  日期时间(本地时区)              级别 启动后秒.毫秒    tag   内容
```

`info` 级别会记录：版本/板型/日志路径横幅、各缓存分配大小、模型加载与每 ~10 秒一行状态、触摸芯片与 evdev 探测结果、每次按键、每次触摸抬手（upstream 触摸端口自己打的一行，带坐标）、设置/商店/重置/清空存档的操作、音频会话开/关与失败原因、电池状态变化、存档加载/版本、错误与警告。

每 10 秒一行的状态汇总（`tag = main`），内容示例：

```
status: 24.8 fps (248 frames), render 21.3 ms flush 9.8 ms, dt max 48.2 ms | rss 18432 KB | llm 3 dec avg 412.5 ms max 690.1 ms conf 0.72 | bat ok 4012 mV st 2 | vol 80 | bright 70 | screen on
```

依次是：帧率与帧数、平均渲染/送显耗时、最大帧间隔、进程 RSS、LLM 已决策次数/平均/最大耗时/平均置信度、电池是否可用/电压/状态、音量、亮度、屏幕状态。

`debug` 级别额外记录：每帧触摸事件与抬起/移动明细、每个音效 cue 的播放情况、LLM 每次决策（slot、generation、输出、紧迫度、置信度、耗时）、电池每次采样原值。

### 在设备上调日志（不用重新编译）

在可执行文件旁放一个 `debug.cfg`（纯文本 `key = value`，`#` 开头为注释；包里附了 `debug.cfg.example`，复制改名为 `debug.cfg` 即可），改完重启应用生效：

```ini
# apps/pocket_tank/debug.cfg
log_level = debug        # error | warn | info | debug | none（默认 info）
log_max = 4194304        # 单个日志文件上限，字节，默认 4 MB
# log_file = /tmp/pocket_tank.log   # 改日志落点，默认 <app>/logs/pocket_tank.log
# atten = 72               # 音频衰减 0..255，越大越小声，默认 72
# touch_dev = /dev/input/event1    # 直接指定触摸 evdev，跳过自动探测
# touch_name = cst816      # 自动探测时匹配的设备名片段（默认 cst816/cst8）
# touch_swap = 0           # 交换 X/Y
# touch_mirror_x = 0       # X 镜像
# touch_mirror_y = 0       # Y 镜像
```

优先级：命令行参数（`--log-level` / `--log-max`，启动器不会传，手动跑时可用）> 环境变量 `PT_LOG_LEVEL`、`PT_LOG_MAX`、`PT_LOG_FILE`、`PT_LOG_STDERR=1`（同时打到 stderr）、`PT_ATTEN`、`PT_TOUCH_*` > `debug.cfg` > 默认值。

> 日志写在 TF 卡上，`debug` 级别下触摸日志每帧一条，长时间开着会让卡持续写入，排查完记得改回 `info` 或 `none`。

## 平台层要点（排查时用得上）

- **显示**：`/dev/fb0` 要求 `360×360 32bpp`；校验失败会在日志里写明并退出。画面是 466×466 的 `TANK_ROUND`，`display_port.c` 用**两遍可分离盒式滤波**（面积覆盖，精确权重，2–3 抽头，`s_xt/s_xw/s_yt/s_yw` 在 init 时预计算）缩放到 360×360 并同时完成 180° 翻转，再写入 XRGB8888。相比原来的最近邻点采样（会丢掉约 23% 的行/列，1 px 细线可能整条消失），现在每个源像素都参与、1 px 线不再丢失，文字/图标边缘更完整。双缓冲用 `FBIOPAN_DISPLAY` + `FBIO_WAITFORVSYNC`，失败则退回单页。
- **触摸**：`touch_evdev.c` 读 cst816t evdev（0..359）→ 线性缩放到 466 网格 → `esp_port.c` 以伪 CST9217 报告交给 upstream `touch_port_ft3168.c` 做 180° 镜像和圆屏校准（`board_is_round()`，`CAL_LAND 10` / `CAL_R_Y_GAIN 1.059` / `CAL_R_Y_OFF 13`，main 里 `touch_port_set_bias(-10)` 抵消）。不对位时先用 `touch_mirror_x/y`、`touch_swap` 试方向；日志里 `touch` tag 会打出每次抬手的原始与映射坐标。
- **音频**：`audio_port.c` 独立线程把 16 kHz 单声道混音线性 3 倍上采样成 48 kHz 立体声 S32_LE（960 帧一块），先 `disc_hw_audio_open` 再开 `pcm_open(0,3)`，退出时先关 PCM 再 `disc_hw_audio_close`。音量 0–100 用混音器自身音量并存 `settings.kv` 的 `volume`；`atten` 只做整机衰减。默认开鱼缸音效，可在设置页静音，不会保留原厂音乐。声音太大/太小就调 `debug.cfg` 的 `atten`。
- **电池**：`battery_port.c` 每秒读 `disc_hw_battery_voltage_uv/current_raw/temperature_decic`，按 1S 锂电分段表得电量。驱动电流原始值为 µA（日志里 1353600 = ~1.35 A）；>20 mA 判充电、<-20 mA 判放电、电流在 ±20 mA 内且电压 ≥4.15 V 判满电。充放电状态变更需连续保持 3 秒才提交（去抖），避免满电末端充电电流在 0 附近脉动时 `FULL/CHARGING/ON BATTERY` 秒级来回跳并误触发插拔提示。头几秒无读数时状态行显示 `bat no`。表不准就改 `CURVE[]`。
- **存档**：全部落在 `<app>/saves/`：`tank.sav`（原子写）、`storage.bin`（货架存储 2.8 MB，首次创建写满 0xFF）、`frame/`、访客/礼物 blob、`settings.kv`。清空存档/重置由游戏内页面和 upstream `progression_erase_all` 完成。
- **LLM**：`advisor_llm.c` 用后台线程跑 `advisor_core`，主线程只取结果；模型或 tokenizer 缺失时退回规则顾问，日志里有 `LLM unavailable` 说明。决策耗时见每 10 秒状态行。
- **息屏降载**：按 POWER 息屏后主循环降到 5 fps（`OFF_FRAME_MIN_MS=200`），`render_frame` 直接跳过（不渲染、不送显），鱼缸模拟仍按真实时间推进；LLM 顾问在息屏期间全局限速为每 15 秒最多一次新请求（`SCREEN_OFF_ASK_US`，被挡下的请求会在下一次状态变化或 45 秒空闲上限时重发）。亮屏的那一帧立即恢复 25 fps 全渲染；`status` 行在息屏时显示约 `5 fps`、`render 0.0 ms flush 0.0 ms`，末尾 `screen off`。
- **LLM 性能采样（临时）**：每次决策额外输出一行 INFO 日志 `prof: prompt N tok, out M tok, ... ms | matmul .. attn .. rmsq .. rope .. swiglu .. fw .. other ..`，数据来自 upstream `q4_model.c` 的 `q4_prof_us[6]`（`q4_clock_us = CLOCK_MONOTONIC` 微秒时钟，全阶段累计；`other` = 嵌入/最终 logits/softmax/tokenizer 与驱动开销，含约 1 ms 的计时自身开销）。这是为后续决策内核/节奏优化收集实机分段耗时用的，优化落地后移除。
- **按键**：`disc_hw_keys_read` — POWER 开关屏/背光，VOL+ / VOL- 调音量并保存，PLAY 仅记日志。
- **退出**：设置页底部最左新增电源图标按钮 **EXIT**（`SET_BOX_EXIT`/`SET_TAP_EXIT`）：点一下即保存存档（`progression_save`）并退出本应用，清理音频/显示/触摸后由固件重画原厂界面。原有 `long_press_exit: y`（长按电源键约 3 秒退出）仍可用。

## 与 upstream v0.4.5 的差异（本地修复，改在 vendored 副本里）

- `upstream/common/render.h` / `render.c`：设置页脚部由 3 个方块（UPDATES | LINK | CLOSE）改为 4 个（**EXIT** | UPDATES | LINK | CLOSE，`SET_NAV_X` 按 4 个重排，EXIT 用代码画的电源符号 + 暖色，其他仍用原图标）；`SET_TAP_EXIT = 17`、`SET_BOX_EXIT = 0`。里程碑详情卡片（鱼卡片弹窗）：不可出售时也立即显示原因行（`KEEP AT LEAST TWO FISH` / `VISITING NEXT DOOR` / `LIGHT ON TO NAME THIS FRY` 等），不再留空一圈等点 SELL 才出现；鱼的头像最小 0.85（小鱼苗不再缩成一点）。静音/拖动等原有逻辑不变。
- `upstream/firmware_main/touch_port_ft3168.c`：设置页收到 `SET_TAP_EXIT` 时经 `s_set_what` 交给 main（日志 `settings: EXIT (leave the app)`）。
- `src/display_port.c`（缩放清晰度 A）：`s_xmap/s_ymap` 最近邻映射换成两遍盒式滤波（水平 466 行 → 360 列中间缓冲 `s_hbuf`，再垂直 360 行直写 fb），权重为精确面积覆盖、归一化到 256，RGB565 在各通道上加权并四舍五入；翻转在抽头表里完成。`flush` 耗时从约 2.5 ms 升到约 4–6 ms（实机 `status` 行可看），仍远低于 40 ms 帧预算。
- `upstream/common/render.c`（文字加粗 C）：`draw_text` 在 `scale == 2` 时把每个亮像素从 2×2 扩成 3×3（右下各多 1 个逻辑像素），字距仍留 1 逻辑像素；scale 1 与 scale 3 保持原样。用于弥补 466→360 缩放后 2×2 笔画只剩 1.55 px 易发灰/断笔的问题。想关掉只需把 `draw_text` 里 `if (scale == 2)` 的加粗分支改回普通分支。
- `src/main.c`：`render_frame` 中只有在**没有整页**（milestones / settings / updates / shop / collection / shelf / advanced / setup about 等）时才画点击鱼后的状态卡（`sel = page ? -1 : touch_port_selected()`）。此前页面已打开但仍按 `touch_port_selected()` 画状态卡，会叠在里程碑页和详情弹窗上；10 秒后被触摸端口的 `s_sel` 自动消失逻辑清掉，于是表现为"卡片挡住页面、过一会儿盲操消失"。收到 `SET_TAP_EXIT` 时存档、`audio_port_sleep`、置退出标志。
- `upstream/common/tank.c`：新缸水草每根高度由 `VEG_START±0.04` 改为 `VEG_START±0.17`（0.18..0.52，床均值仍约 0.35，不影响生长/舒适度）；剑叶草种下/复位用 `veg_plant_seed` 同样按株随机；剪刀 `veg_cut` 每根被剪到的草在剪切线高度附近随机（×0.86..1.06，夹在 `VEG_NUB` 与旧高度以下），不再剪成一条直线。存档仍然按株写 `veg_h`，旧档直读。
- `src/advisor_llm.c`：已经是绝对路径的模型/tokenizer 不再先拼一次 `app_dir()` 产生无用的 `...//...` 探测警告。当前额外开启了 `q4_clock_us` 并每次决策打 `prof:` 一行（临时性能采样，见上）。
- `src/main.c`（息屏）：`render_frame` 在息屏且不在加载/引导动画/擦除页时直接返回，不渲染也不 flush；主循环息屏时 200 ms 一拍；`tank_tick` 的顾问通过 `advise_tick` 在息屏时限速（`SCREEN_OFF_ASK_US`）。
- `upstream/common/llm/advisor_core.c/.h`：仅新增 `advisor_core_last_prompt_tok()`（记录上次决策的 prompt token 数，给 `prof:` 日志用），推理逻辑未改。
- `src/battery_port.c`：电池 INFO 日志只在状态变化（充电/放电/满/首次成功）时打，避免电压在 56/57% 边界抖动导致每秒一条；逐秒采样仍在 DEBUG。

## 已知限制（第一版）

- 无网络：更新页只显示、检查更新返回无更新；`net_port_stub.c` 全桩。
- 「MY TANKS」货架页面入口未接入（货架存储与逻辑在，UI 入口没开）。
- 无 IMU：不跟随旋转，固定竖屏。
- 首次启动湖草背景烘制与 LLM 首次推理会占用几秒；若实机内存紧张，日志 `rss` 与 `render` 耗时可用于判断是否要关 `GRASS_LOOP_ON`。
- 触摸方向/校准值、电池曲线、音量衰减是照文档与 upstream 推算的，实机可能需按上面几节微调。

## 许可

upstream pocket-tank 采用 PolyForm Noncommercial 1.0.0（仅限非商业用途），见 `upstream/LICENSE` 与 `upstream/NOTICE`。DISC SDK 的 `libdisc_hw.so.1` 为二进制分发，tinyalsa 为 BSD。内部自用/个人非商业折腾没问题，商用请先解决 upstream 授权。
