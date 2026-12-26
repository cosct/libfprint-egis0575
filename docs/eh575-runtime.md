# EH575：三帧校准与 v7 实验

适用范围：`feat/eh575-adaptation-foundation` 开发分支，基线 `8af927f`。已发布的 0.2.5 没有这些开关。默认仍用 model-5、`centered`、10 个录入样本、250 ms 固定等待，保存 v6。**v7 仅用于隔离实验。没有证据表明它解决了 [SF314-43 的低匹配分问题](https://github.com/cosct/libfprint-egis0575/issues/1)。**

## 实验开关与模板兼容

| 选项 | 作用 |
|---|---|
| `EGIS0575_ENGINE_INPUT=profile-308` | 启用 v7，新录入使用本地 308×154 特征坐标。 |
| `EGIS0575_ENGINE_INPUT=profile-180` | 启用 v7，新录入使用直接输入 180×91 特征坐标。两种输入的传感器图像都是 103×52。 |
| `EGIS0575_ALLOW_V7=1` | 允许验证 v7，保留 `raw`/`centered` 等原定录入设置。以上两种 `profile-*` 设置也会允许验证 v7。 |
| `EGIS0575_ENROLL_DIVERSITY=1` | 独立启用 model-5 同位置重试，适用于 v6 和 v7 新录入。默认仍接受已通过提取和序列化的高相似候选。 |

模板由 `egis0575-template.c` 验证，离线工具链接同一解析器。v3 走 legacy；历史 v5 `(yaay)` 走 raw；v6 `(yyaay)` 走模板内的 raw/centered。开启实验不会给旧模板改标签、重建或删除模板。v7 `(yyyaay)` 的前三字节为 `7`、主机处理策略 `1`、几何 `0=308×154` 或 `1=180×91`，之后为 1–20 组特征。组内仍有尺寸、记录数、坐标、角度、长度和通道检查。未知版本、策略或几何以及尺寸冲突均拒绝，验证始终服从模板。改变取样、修复 padding 或变换顺序需另分配策略编号。模板里没有坏点表、背景图、VDM 或指纹图像。

v7 要求全宽、完整校准、固定等待和标准 NBIS 检查。与 `SKIP_CALIBRATION`、`AGC`、`ENGINE_QUALITY=native/shadow`、`ENGINE_RESCUE`、生效的 `ADAPTIVE_SETTLE`、`DISABLE_STRETCH`、PGM 采集模式互斥（各变量前缀 `EGIS0575_`）。v7 自行选帧，不叠加 `ENROLL_SELECT`。禁用实验时对合法 v7 返回 `NOT_SUPPORTED`，不会改走旧路径。旧版驱动也无法验证 v7。切勿把实验模板用作唯一登录手段，或覆盖系统指纹。

## 一次操作如何处理

1. 每次重新读取 `72` 校准块和模式 0 的 `62 67 03` 回复。检查长度、VDM 尾部及 AD80（`>185` 拒绝）后才上传。v7 和空闲诊断不采用历史或模板内的 VDM 回退。只有 `73` 上传成功、对应数据代次一致且 `fill_mean` 有效，才允许建表。
2. 复用原有 `64 14 ec` 三帧连续预热读数。每帧必须是 5356 字节、非匀色、标准差小于 10。按各帧的向下取整均值标记绝对差大于 32 的点，取并集并向线性后继扩展一格。索引 2626 被标记或标记数超过 2678 时拒绝。建表后擦除三帧副本。中途按压、换代或重领接口会丢弃未完成的采样。同一操作中完整的表可随同一 VDM 重新上传成功后复用。取消排空、完整重校准、操作结束或关闭会清理缓存；不写磁盘。
3. 保留现有手指检测、固定等待及 1400 ms 回合上限。对合格输入执行坏点统计与减最小值、反相、角区归一化、AD80 和脊线检测。`A55C` 最多看 5 帧，确认后 `A30C` 最多再看 10 帧。按质量及角区结果更新最佳帧；稳定、质量跌落、达到帧数上限或确认空闲抬指时收尾。空白、异常中断或超时不会提交之前的最佳帧。保留获选曝光对应的原始帧，供原 NBIS Stage-2 检查。
4. 对入选的已归一化图像做对比度 140、两轮修复、垂直翻转。Linux 显式取 padding 0，保留未修复点则拒绝。目标 `B848` 入口的尾字节依赖调用现场，校准寄存器、三帧时序、两版机器码模拟见[证据与限制](eh575-calibration-evidence.md)。没有新增 Windows `85D0` 专用寄存器序列或 `0x26` 网格写入。
5. 每次完成的窗口最多提交一个录入候选或一个验证 probe。一次 probe 可与多组同尺寸的已存特征比较。实时特征下限 11，持久化组下限 5，同一对的 `score >= 660 && votes >= 5` 才接受。无可用 probe 返回重试；有效 probe 未命中返回不匹配。没有跨尺寸比较、回退到其他预处理或降低门限。阈值在两种几何上的风险仍需独立标定。录入时，接触未确认、获选帧 NBIS 拒绝和修复失败分别报告 `profile-down-failed`、`stage2-reject`、`profile-repair-failed`，每个完成但未通过的窗口计一次拒绝。超时和异常中断直接丢弃窗口。
6. 可选 diversity 策略对任一已入池样本满足 `score >= 240`、票数至少 2、两个平移量绝对值均小于 20、旋转距离小于 20° 的候选要求换位置。相同分数取最早同位置阶段。连续 4 次拒绝或两倍目标数的提交仍未完成即失败；轮询帧不计入总提交。上述阈值保留现有像素单位，几何不同时物理覆盖可能不同。这一 Linux 策略与 Windows `REDUNDANT_*` 配置仍有差距。

## Linux 应答与真机检查

**记录证据**：SFX14-41G、`1c7a:0575`、0.2.5-1，2026-12-25 至 26 UTC。对 `fprintd` 日志按 `RX complete for post-cal[index]: actual=7` 过滤，按 systemd 服务运行分组，共 4 次运行、4864 条相符的完整 `SIGE … 01` 短回复。按 `(index, 七个字节)` 去重得到 15 个样本，覆盖 14 个表位置，`[11]` 的数据字节有 `aa/ab` 两种。`tests/test-egis0575.c` 的 `protocol/linux-short-acks` 逐项检查命令表、成功、截断和失败状态。日志中的索引与表关联得出命令类型；这是已有驱动的应用日志。没有把长度超过 7 的前缀、未观察到的上传 ACK 或图像数据放入夹具。未实测的命令仍使用明确标注的合成回归。

从仓库根使用独立构建目录。`profile/usb-local` 和 `profile/usb-sensor` 用模拟 USB 设备跑完整初始化、三帧预热、八次录入、重新上传、FP3 序列化与读回。两组都检查异常匀色帧中断后请求重试、无匹配调用，下一次成功按模板的几何对每个特征组比较一次。

```sh
meson setup build-eh575 libfprint -Ddrivers=egis0575,virtual_image -Dintrospection=false -Ddoc=false -Dinstalled-tests=false -Dgtk-examples=false
meson compile -C build-eh575
meson test -C build-eh575 --suite unit-tests --print-errorlogs
make -C tools check
make -C tools BUILD="$PWD/build-eh575" egis0575-replay-nbis
tools/egis0575-replay-nbis --self-test
```

**仅在有读写权限、设备空闲且传感器上没有手指时**，可运行 `build-eh575/examples/egis0575-idle-check --run-idle`。它使用构建目录中的库和正常初始化/上传/关停路径，会与设备通信。工具关闭常用转储开关，只打印白名单中通过校验的短回复和坏点数；三帧完成后在请求按压前停止。内部 `EGIS0575_MASK_DIAGNOSTIC=1` 只供该工具的 capture 使用。无图片返回，工具只将约定的完成提示及正常关闭计为成功；15 秒后请求取消，传输及关停仍需排空。当前设备节点因缺少写权限在打开时返回 `EACCES`，没有采到本轮新回复。不要上传原始日志或生物数据。

## 两种几何的离线对照

`--compare-geometry` 在同一张入选图上分别提取两种尺寸，仅打印汇总，不加载指纹模板。普通 `egis0575-replay` 省略 NBIS；`egis0575-replay-nbis` 对 v7 启用与驱动相同的 Stage-2 和 pixman 缩放。两种程序均可使用 `--print` 回放指定的测试模板。v7 只接受模板自身策略和固定等待，自动平均空闲背景，不接受外部 mask；旧模板的 `--input profile` 仍为旧的单帧离线对照。

```sh
tools/egis0575-replay-nbis --compare-geometry /path/to/private-sessions --settle-ms 150
tools/egis0575-replay-nbis --compare-geometry /path/to/private-sessions --settle-ms 250
```

每个目录需有 `cal_read.bin`、含 `fill_mean` 的 `meta.json` 和 `session.tsv`，前四列依次为 `seq, t_ms, role, file`，用制表符分隔。前三帧为连续的 `warmup`，之后按时间顺序回放第一轮按压。每帧是 5356 字节的本地文件。仅使用可信的私有输入。缺帧、记录提前结束、超时或抬指不明确时不会把暂存候选当成成功选帧。

**单机历史记录，非验收**：本地 54 组会话共有 162 帧预热数据，3 组 VDM 被拒绝，51 组成表，其中 2 组含坏点。49 组在预热和保留的最后一帧空闲数据之间省略了部分轮询；均缺少可验证的上传应答。下表为启用 NBIS 的统计，每行独立回放相同的 54 组。平均数只覆盖完成处理的图像。

| 等待 | 选帧未完成 | 按压确认失败 | NBIS 拒绝 | 修复失败 | 完成处理 | 308×154 平均特征 | 180×91 平均特征 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 150 ms | 31 | 1 | 1 | 1 | 17 | 473.88 | 184.82 |
| 250 ms | 44 | 0 | 1 | 1 | 5 | 492.20 | 183.60 |

不做 NBIS 检查时分别完成 18、6 组。两种尺寸在所有完成组均达到 11 个特征。此前录制的窗口长度会直接影响结果；特征数量不能预测同指得分或误受风险。没有验证已有系统指纹，也没有将会话的 `same/other` 标签扩写成受试者身份。跨机型判断需要[独立、按身份标注的按压和预登记计划](eh575-acceptance.md)。

## 休眠和 USB 消失

沿用 libfprint 的取消式休眠。运行中的长操作被取消时返回 `BUSY`，`suspend` 返回 `NOT_SUPPORTED`，仍需配对 `resume`；下一次操作重新初始化、校准和预热。不提供触摸唤醒主机。`notify::removed` 或 USB `NO_DEVICE` 终止旧对象的采集与关停，等待在途传输回调排空，已完成的操作不重复上报。上层需等待重新枚举并打开新对象。公共 `fp_device_close` 对已移除且无在途任务的休眠对象允许清理，仍在总线上的休眠设备保持 `BUSY`。这些路径已用合成 USB 与虚拟设备测试。固件掉电后不再枚举仍需在系统或硬件层恢复。
