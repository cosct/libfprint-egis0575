# libfprint-egis0575 — EgisTec EH575 (1c7a:0575) Linux 指纹驱动

> [English version](README.en.md)
>
> **安全 / SECURITY：历史版本已报告实际误接受。** 历史本地版本 `0.2.2-1.1`
> 曾报告使用不同/未录入手指也得到 `fprintd verify-match`。确切根因尚未证实；
> 请勿将未经安全验收的构建作为唯一认证方式，并保留密码等替代认证方式。
> 本警告取代旧版“达到 KDE 解锁水准/安全已验证”的全局结论。当前已发布版本为
> **`0.2.5-1`（tag `egis0575-v0.2.5`）**，尚无系统安装后的独立硬件与带身份标签的
> FAR/FRR 安全验收；历史单机观测保留在
> [Local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks)。
> 重新录入本身不是安全证明，历史统计不适用于新的预处理/匹配器。

本项目为 EgisTec EH575 指纹传感器（Acer SFX14-41G 等机型）开发 Linux 驱动。
驱动源码随本仓库分发（`libfprint/` 子树，含上游 libfprint 完整历史），逆向
研究与工程决策留档 docs/，最终目标是产出可提交给
[libfprint 上游](https://gitlab.freedesktop.org/libfprint/libfprint)的驱动；
目前不能宣称达到安全解锁标准。

## 0.2.5 更新摘要

已发布版本为 **`0.2.5-1`**（tag **`egis0575-v0.2.5`**）；以下为实现改动，尚无系统安装后的独立硬件/安全验收：

- **model-5 输入与模板**：新录入默认使用 103×52 warm-background signed-centered
  输入，version-6 `(yyaay)` 模板记录 `raw`/`centered` tag；验证遵循已存策略。
  兼容读取历史 v5（raw）与 legacy/v3，不自动迁移、删除或要求重录已有可读模板。
  **降回 `0.2.3` 可能不能读取新 v6 模板**。
- **录入池与定稿**：默认 10 个样本，`EGIS0575_ENGINE_SAMPLES` 可配 8..20。
  通过 engine 提取与序列化的高相似候选仍入池并推进阶段；达到目标后执行
  directed pool、priority/merge/finalize，保存合并后的 feature groups。
- **图像性能**：优化 3×3 中值计算与两行缓冲、stretch 查表和复用直方图的脊线统计；
  质量分类与特征提取复用 engine 输入。已有像素/统计等价合成测试，不据此承诺真机提速。
- **验证与生命周期**：每个 probe/gallery pair 只匹配一次，早退、最终判定和日志
  复用结果；修复首按就绪、`finger-needed`/`finger-present` 状态、retry 与 shutdown
  收尾。默认 250ms settle、6-probe 上限及同一 pair 的 **660 分 / 5 票**不变。
- **合法已存 group**：v5/v6 gallery 解析下限为 **5** 条 feature records，支持合法
  合并 group；实时候选/probe 的质量下限仍为 **11**，验证门仍为 **660/5**。
  尺寸、通道、长度、坐标及取向校验保留，不是降低实时接纳门。
- **两项默认关闭的实验已包含**：`EGIS0575_ENROLL_SELECT=1` 只影响后续 v5 新录入；
  `EGIS0575_ADAPTIVE_SETTLE=1` 仅用于 v5 verify，固定非空
  `EGIS0575_FINGER_SETTLE_MS` 优先。rescue、native/shadow、AGC、feedback、second
  chance 也默认关闭；不声称完整 Windows parity 或安全验收完成。

## 本地适配开发（未发布）

当前开发分支增加了 Windows 3.7.2.1 适配基础与代码重构，**不属于已发布的 0.2.5 包**，
也未系统安装或进行真实 USB 验收：

- **模块重构**：全部 EH575 源码收拢至 `libfprint/libfprint/drivers/egis0575/`；报文表迁至
  `egis0575-packets.h`，模板/Stage-2/调试落盘分别拆至 `egis0575-{template,stage2,debug}.{c,h}`，
  离线前处理共用逻辑收拢至纯头文件 `egis0575-preprocess-internal.h`；`libfprint-2.so` 零 `egis` 导出。
- **ACK、`fill_mean` 与 VDM 校准元数据**：对已确认的 ACK 命令检查准确长度、`SIGE` 与成功字节再推进校准状态
  （64/72 原始数据及 97/71 未确认字段不套用统一成功位，shutdown 保持 best-effort）；
  分离追踪 VDM-only 来源、数据/上传 generation，并在零额外 USB 流量下从 `CAL_PHASE_3[0]`（`62 67 03`）
  采集 `resp[9]` 作为 `calib[0x14FA]`（`fill_mean`）。已加入本机 `60/61` 完整短回复回归。其余 12 个键的来源和局限见[校准证据](docs/eh575-calibration-evidence.md)。
- **[v7 运行时实验](docs/eh575-runtime.md)**：默认关闭。`EGIS0575_ENGINE_INPUT=profile-308` 或 `profile-180` 用现有三帧空闲读数建立本次操作的坏点表，接入 AD80、选帧、NBIS、修复与垂直翻转。两种几何分开保存，禁止混用。`EGIS0575_ALLOW_V7=1` 可只启用验证。旧版驱动无法验证 v7，请仅用隔离测试模板。
- **录入与设备生命周期**：`EGIS0575_ENROLL_DIVERSITY=1` 可单独试验同位置重试。移除设备时取消并排空传输，支持清理休眠期间移除的设备。实际唤醒恢复与[跨机型验收](docs/eh575-acceptance.md)仍待实测。
- **空闲背景**：仍需连续 3 帧通过预热检查。前 4 个合格样本逐像素取平均，随后用权重 1/4 的指数移动平均跟踪漂移。这会改变 `centered` 图像的像素值，实际识别效果待真机对照。
- **录入模板**：[PR #7](https://github.com/cosct/libfprint-egis0575/pull/7) 在新录入定稿时过滤越界坐标与无效角度，丢弃不足 5 个有效特征的组。旧模板不会被改写。
- **离线回放**：`make -C tools check` 仅用合成数据自测。`egis0575-replay --compare-geometry` 可在无模板时比较两种尺寸。另有 `egis0575-replay-nbis` 为 v7 加入 NBIS Stage-2。v7 固定平均背景，旧模板可选 `--bg-avg`。请勿上传原始帧、模板或会话记录。
- **180×91 几何与混合尺寸防护**：实验引擎可分别验证 308×154 与直接输入 180×91，提取/匹配/定稿均拒绝混合尺寸，
  并提供独立反相与垂直翻转步骤，不改变既有 308×154 运行时模板。
- **独立离线前处理模块群（均不被默认驱动调用）**：
  - `egis0575-preprocess.c`：三帧坏点 mask 基础门、`85D0` 6 字节 `0x26` 检测网格坏点避让搜索
    （`egis0575_p_adjust_detect_grid`）、显式 mask/`fill_mean` 统计与减最小值、整数 offset/Otsu/gain/contrast 与反相。
  - `egis0575-preprocess-corners.c`：独立 160×80 coherence 角区归一链（不以六类质量模型替代）。
  - `egis0575-preprocess-repair.c`：方向、插值与逐点即时更新修复（5357B 完整 mask 与只读 5356B 校准 host 包装，
    显式 padding；目标版 B848 入口另有 56 组受控对拍）。
  - `egis0575-preprocess-quality.c`：144×80 `AD80` 质量模型（18/18 DLL/C 对拍一致）与 `78B4` VDM 手指在位门（`quality > 185`）。
  - `egis0575-preprocess-select.c`：`154E8` 脊线/占比检测（36/36 DLL/C 对拍一致）与 `A55C`/`A30C` 离线多帧选帧状态机。
  - `egis0575-preprocess-profile.c`：区分 `CAPTURE_SELECTED` 与 `BOOT` 的离线单帧变换（支持外供质量与自包含 AD80 双入口）。
- **离线验证汇总**：普通与 ASan/UBSan 完整 `unit-tests` 均 **13/13**（含 10 组 EH575 单测及显式泄漏检测）通过；
  3.7.2.1 UMDF DLL 真实机器码差分对拍累计通过 **789 组基础/角区/修复 DLL 夹具（769 个 C 目标）**、
  **18/18 AD80**、**36/36 154E8** 与 **24/24 混合 profile**（含 3/3 自包含 measured 控制）。
  旧模板、默认输入、实时特征下限 11 与 `660/5` 匹配门保持不变。详见 [适配边界](docs/optimization-plan.md#本地适配基础开发分支未发布)。

## 安装

- **Arch**：`yay -S libfprint-egis0575`（AUR 与本仓库同名同源）
- **Debian / Fedora**：[GitHub Release](https://github.com/cosct/libfprint-egis0575/releases)
  提供 `.deb` 与 `.rpm`（每个 `egis0575-v*` 标签自动构建发布）。当前 Debian
  打包的 `Version` 与 `Provides` 版本带 `1:` epoch，`.deb` 文件名不带 epoch
- **本地开发**：`makepkg -f -i`（根目录 PKGBUILD，从工作树构建）
- **模板升级/降级边界**：v0.2.0 曾丢失取向字段；0.2.5 新 engine 模板为
  **v6**，兼容读取历史 **engine/v5（raw）** 与 **legacy/v3**。
  **降回 `0.2.3` 可能不能读取新 v6 模板**。升级不要求自动迁移、删除或重录
  已有可读模板，也不读取用户原始指纹数据。旧 v1/v2 未标记预处理语义，仍以
  `DATA_INVALID` 拒绝。只有用户决定替换不可读旧录入后才手动删除（如
  `fprintd-delete`）并重录；这不代表误接受已修好。

### Ubuntu 26.04：依赖与容器安装检查

**按发行版选择 `.deb`，不要混用二进制产物：**

- **Debian**：下载并安装不带 `ubuntu26.04` 后缀的 generic 包，依赖 `libgusb2`。
- **Ubuntu 26.04**：只下载并安装 Ubuntu 26.04 原生构建的后缀包，依赖 `libgusb2a`，
  不使用 generic Debian 包。目标文件为
  `libfprint-egis0575_1.94.100+egis0575.0.2.5-1ubuntu26.04_amd64.deb`，
  包内版本为 `1:1.94.100+egis0575.0.2.5-1ubuntu26.04`；原生包已在
  [CI 50134618452](https://github.com/cosct/libfprint-egis0575/actions/runs/50134618452)
  通过软件安装和动态链接门禁。

真实 [CI 50127761253](https://github.com/cosct/libfprint-egis0575/actions/runs/50127761253)
中，bookworm 构建的 generic 包在 Ubuntu 26.04 上通过了安装、系统库替换及
`fprintd`/PAM 保留检查，但 `ldd -r` 报告缺少 **7 个 `LIBGUSB_0.1.0` 版本符号**。
这证实该 generic 二进制与 Ubuntu `libgusb2a` ABI 失配；两者虽提供相同
`libgusb.so.2` SONAME，**不能将 `libgusb2 | libgusb2a` 当作可互换依赖**。
原生 Ubuntu 包的兼容性必须另行验证，不能因修改依赖或版本后缀就宣称成功。
**不要添加 Debian 源或混装 Debian 的旧 `libgusb2`。** 本包保留
`Conflicts: libfprint-2-2`，替换系统库包而不是删除 `fprintd` 或 `libpam-fprintd`；
若 apt 模拟计划删除这两个包，应停止安装。

[容器安装门禁](packaging/deb/test-ubuntu-install.sh) 仅用于可丢弃的 `ubuntu:26.04`
容器，要求 Ubuntu `VERSION_ID=26.04`、存在 `/.dockerenv` 且 uid 为 0；任何 apt
操作前还要求包内 Version 以 `ubuntu26.04` 结尾、Depends 明确依赖 `libgusb2a`，
不能含 `libgusb2` 或 libgusb 二选一依赖，否则失败退出，防止错用或仅重命名 generic 包。
只读挂载脚本和单个 `.deb`，不要映射 USB、D-Bus 或指纹存储。在该容器中运行
（**不是在宿主机上运行**）：

```sh
sh packaging/deb/test-ubuntu-install.sh \
  /absolute/path/to/libfprint-egis0575_1.94.100+egis0575.0.2.5-1ubuntu26.04_amd64.deb
```

检查覆盖原生 Ubuntu 源的依赖模拟与实际安装、`apt-get check`、驱动版本、系统库替换、
`libgusb2a` 安装来源、`fprintd`/PAM 包及版本保留、PAM 配置摘要不变，以及
`ldd -r`、`RTLD_NOW` 基本装载和 `LD_BIND_NOW=1 fprintd --help`；失败保留诊断输出，
不会启动验证或采集。上述原生包检查已通过安装、fprintd/PAM 保留和动态链接。
该 0.2.5 发版 CI 中原生单测 6 组通过，`fpi-assembling` 因缺少可选 Cairo 开发依赖跳过；
当时四组 EH575 测试均执行。以上结果仍不是完整 ABI、实机 USB 或安全验收。
[Issue #4](https://github.com/cosct/libfprint-egis0575/issues/4) 中混装旧库后能采集但
随后 USB 消失，仍是独立的、尚未归因或修复的问题；不能把该故障归因于上述 ABI
失配，也不能宣称原生构建或依赖修正已解决 USB 故障。

## 解锁时怎样按指纹

启动和传感器自动恢复时先移开手指。驱动收到连续 3 帧合格的空闲图像后，
就会通过 `finger-needed` 表示可以按压。此时把手指平放在传感器上，
保持不动直到收到结果。检测到按压后，`finger-present` 会变为真。

- 若提示按得太快（`verify-too-fast`），下次按住久一点。默认稳定等待为 250 毫秒。
- 若提示移开后重试（`verify-remove-and-retry`），先完全抬起手指，再等传感器就绪。

具体提示取决于 fprintd 和锁屏界面。请保留密码等备用认证方式。

## 当前状态与历史证据

- **历史集成结果（非安全验收）**：press 采集 + Windows 引擎移植曾在
  KDE/fprintd/Bitwarden polkit 走通。旧管线单机离线 6 真/12 假比较的
  FRR/FAR 0%、旧 C 标定 47 分分离余量（335 vs 288）仅适用于当时数据与
  版本；不能用于新管线/匹配器，也不能抵消本次实际误接受报告。详见
  [comparison §6/§9](docs/comparison.md#6-windows-引擎移植终局方案)。
- **历史优化**：v0.2.1 同点拒绝阈值 650、230/500ms 空闲轮询；后续加入
  120ms 活跃轮询、250ms 稳定窗、内嵌校准恢复副本及 USB 自动挂起防护。
  旧跨 close 校准快路径已改为恢复 fallback；电源管理细节见故障排除。
- **0.2.5-1 与历史本机观测**：0.2.5-1 实现改动见上方[更新摘要](#025-更新摘要)，
  具有完整合成回归覆盖，但尚无系统安装后的独立硬件/安全 FAR/FRR 验收。
  此前有限单机检查（含历史 `build-check`、shadow/rescue 局部观测与限制范围）统一保留在
  [Local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks)，
  不外推到 legacy/v3、其他机型或完整 Windows parity。rescue、shadow/native、AGC、
  feedback、second chance 与两项选帧/自适应实验默认关闭。

### 已有加固与 0.2.5 实现边界（尚无安装后独立硬件验收）

- **已知证据（legacy matcher）**：实际 C matcher 的合成特征复现中，多个 probe 点复用一个
  gallery 特征可得 **390 > 335**，关闭 second chance 也会发生。这只证明
  matcher 层缺陷，不是完整 NBIS+USB 误接受复现，尚未证明实际报告的全部根因。
- **legacy/v3 待验收匹配策略**：聚类前仅保留双向互为**唯一**最近邻（两方向的
  并列均拒绝），两组特征数均须在 **11..120**。不降阈值：best **335**、agree
  **150**、录入同点拒绝 **650** 保留，但未按新管线/匹配器重标定；不是 v5 判决。
- 在检用 `ABS(val-bg)>15`；图像用 `CLAMP(128+val-bg,0,255)`，无背景均
  保持原值，padding 复制行末。warmup 须连续 3 个完整、非均匀且 `std<10`
  的空闲帧，4 秒期限内未取得则干净失败并提示抬手重试；stuck-presence 超过
  4 秒也不得吸收结构化帧，继续等抬手。低特征/重复录入候选连续拒绝的前三次
  提示重试，第四次失败，绝不强收；Stage-2 轮询失败不计入该候选预算。
- legacy/v3 的 feedback 与 second chance 默认 **OFF**，各自仅显式环境变量 `=1` 开启。
  回授必须是**同一个 probe** 对原始 `n_enrolled` 帧严格通过，且自身分数
  **≥365**；另一 probe 使 action 成功不构成回授资格。原始录入帧始终锚定。
  回授去重同时检查与顺序无关的完全重复帧，不能靠“描述子高度重复使自匹配
  <650”绕过同点门；验证日志的 best 分数现在只报告实际通过/被选中 probe。
- **v3** 保留 tuple `(yaa(qqyay)ay)`，以版本 **3** 明确标记 signed-centered
  预处理与新 matcher 策略，固定默认几何；旧 v1/v2 用 `DATA_INVALID` 拒绝。
  加载时校验每帧 11..120 特征、重复帧（与顺序无关）/坐标、取向及图像边界，
  保留校准 fallback（详见 protocol §6）。离线评测工具同样只读取 v3，并拒绝
  旧格式及越界/重复帧。
  每个新 action 仍完整 reset/poll/read/reset/upload；第 2 次破损读优先模板
  副本，否则 `last_session_cal`，adopted 首帧全 0/FF 则清缓存并有上限重读。
- **engine/v5 是默认新录入路径**：`EGIS0575_ENGINE` 未设置或为空时选择 v5；
  精确 `=0` 才选择 legacy/v3，精确 `=1` 显式选择 v5，其他非空值告警后仍用 v5。
  新模板为 version 6 `(yyaay)`，第二字节记录 `raw`/`centered` 输入策略；历史 version 5
  `(yaay)` 模板按 raw 兼容读取。新 v5 录入默认使用 centered 输入、10 个样本，
  `EGIS0575_ENGINE_INPUT=raw|centered` 可做 A/B，`EGIS0575_ENGINE_SAMPLES` 可在
  8..20 内覆盖。达到样本数后运行已用 pinned DLL 合成夹具对拍的 directed pool/
  priority/merge/finalize，并把合并 feature groups 写入模板；通过 engine 提取和序列化
  的 `HIGHLY_SIMILARITY` 对应候选仍入池并推进阶段。验证始终按已存模板类型分派，不由
  环境变量切换，不自动转换、迁移或删除现有模板，也不在两条路径间自动回退。
  v5 不套用 legacy 的 335/150 或 feedback/second chance。任一有效 probe 对 gallery
  同时达到 `votes >= 5 && score >= 660` 即成功早退，否则最多收集 6 个 probe。已开始的
  按压回合在抬指或帧回调检查到 1400ms 回合超时时收尾：有有效 probe 但无通过 pair
  （包括零票/低票）为 `NO_MATCH`，没有有效 probe 才为 `RETRY`；未接触的 idle verify
  继续等待。1400ms 不是整个 action 的总期限。rescue 仅使用显式保留的实时 probe 图像，
  从不序列化，与现有 v5 payload 兼容。Windows 的完整 WinBio `REDUNDANT_*`、总尝试
  状态以及 AE/反馈持久化仍未完整移植；v5 日志中的 `attempts`/`pooled` 只是 Linux
  诊断计数，不是 Windows `MAX_ENROLL_TRY`/`CurrentEnrollNum` 的等价实现。
- **合成回归结果**：当前分支共 10 组 EH575 单测（`egis0575`、`egis0575-matcher`、
  `egis0575-engine`、`egis0575-quality` 及 6 组离线前处理 `egis0575-preprocess*`；
  0.2.5 发布包为前 4 组），配合离线工具 `make -C tools check` 与 Python
  `egis_matcher.py --self-test` 策略套件，均通过普通与 ASan/UBSan + 显式泄漏检测。
  测试只使用合成特征/帧，不是真机按压、用户模板或 FAR 证明。历史真实帧离线对拍不属于
  当前真机验收，其分数尺度也未作安全标定。250ms 稳定窗、AGC 默认关不变。

## 文档导航

按问题找章节（双语对照的总索引见 [docs/README.md](docs/README.md)）：

| 想了解 | 去处 |
|---|---|
| 安装/构建依赖了什么 | 本页 [目录结构](#目录结构) · [复现研究流程](#复现研究流程) |
| USB 通信协议与命令语义（CET300 命令集、初始化序列、未解项） | [protocol §2 命令与响应格式](docs/protocol.md#2-命令与响应格式) · [§4 初始化序列](docs/protocol.md#4-初始化序列) · [§10 尚未逆向的部分](docs/protocol.md#10-尚未逆向的部分) |
| 为什么 swipe/NCC/Bozorth3/SigFM 全不行 | [comparison §5 匹配器实验史：七个方案为何全败](docs/comparison.md#5-匹配器实验史七个方案为何全败2026-09-12) |
| 匹配器从哪来、系数提取与验证数字 | [windows-engine-tables](docs/windows-engine-tables.md) · [comparison §6 Windows 引擎移植](docs/comparison.md#6-windows-引擎移植终局方案) |
| Windows 引擎与离线前处理移植及对拍证据 | [windows-engine-pipeline](docs/windows-engine-pipeline.md) |
| Windows 怎么做录入（同点拒绝的出处） | [windows-enrollment](docs/windows-enrollment.md) |
| Windows 实际怎么用传感器（校准缓存、占空比） | protocol §4C 会话实际序列 · §7 在线行为实证（[docs/protocol.md](docs/protocol.md)） |
| 稳定性：陷阱清单、看门狗、挂死恢复 | [protocol §8 已知陷阱](docs/protocol.md#8-已知陷阱历史真机观测新修复待验收) · [comparison §7 稳定性工程](docs/comparison.md#7-稳定性工程历史真机观测新修复待验收) |
| 录入相似阈值怎么标定 | [enroll-sim-calibration.txt](docs/enroll-sim-calibration.txt) · [calibrate-enroll-sim.py](scripts/calibrate-enroll-sim.py) |
| 优化路线与已完成项 | [optimization-plan.md](docs/optimization-plan.md) |

## 关键结论速查

1. EH575 是**图像传感器**（103×52 小图、主机侧匹配，**无死区列**），
   不是 match-on-chip（几何定案见 [protocol §3](docs/protocol.md#3-图像几何已定案)）
2. swipe+Bozorth3（topni1 驱动）是精度差的根源；经典匹配方案（NCC/
   Bozorth3/POC/SigFM/方向场）在本传感器原始信噪比下**全部**无法区分
   同人不同指（[comparison §5](docs/comparison.md#5-匹配器实验史七个方案为何全败2026-09-12)）
3. 本驱动 = EH577 的 press 采集架构 + topni1 校准初始化（EH575 出图
   必要条件）+ Windows model-5 提取链和 v5 feature-record matcher。提取链已按
   vendor DLL 对拍；matcher 普通分支和图像重算 rescue 已有合成对拍，后者仅
   验证期显式启用。尚未完成真机验收，不宣称完整 Windows parity，见
   [windows-engine-pipeline](docs/windows-engine-pipeline.md)。
4. `01 01 01 → 重跑 PRE_INIT` 是 EH575 的本义错误处理
   （[protocol §4B](docs/protocol.md#4-初始化序列)）
5. 早前记录的 topni1 `FPI_DEVICE_Egis0575` 笔误经全历史复核**不存在**
   （[comparison §8](docs/comparison.md#8-已发现的上游问题)），无需回报

## 复现研究流程

```bash
# 0) 一次性：clone 本仓库并构建（驱动源码已在树内 libfprint/）
#    （需要 meson≥0.62 + ninja，以及 glib2/libusb/libgusb/pixman/openssl/
#     libgudev 的开发包；Arch 上再加 gobject-introspection、gtk-doc、glib2-devel）
git clone https://github.com/cosct/libfprint-egis0575 && cd libfprint-egis0575
meson setup build-check libfprint
meson compile -C build-check
# 正常开发环境下运行全部单元测试（含 10 组 EH575）
meson test -C build-check --no-rebuild --suite=unit-tests --print-errorlogs

# 1) 一次性：装临时 udev 规则获得设备直连权限（要 sudo 密码）
./scripts/setup-access.sh

# 2) 无手指探测 20s：验证初始化稳定、背景预热完成、空轮询无超时
./scripts/probe.sh

# 3) 采数据集：按脚本提示按压（先空 3 秒做背景预热）
./scripts/collect-dataset.sh press-test 60

# 4) 列活跃度分析（已定案：103 列全活跃、无死区；脚本供新机型复核）
python3 scripts/analyze-columns.py datasets/press-test-*/
```

Python 脚本依赖见 `requirements.txt`（Python ≥ 3.9 + numpy；
egis_matcher.py 的特征提取与 eval_sigfm 需 OpenCV，hwpoll 另需 pyusb）。本仓库（文档/脚本/工具）与驱动同样
按 LGPL-2.1-or-later 授权（见 `LICENSE`）。

### 驱动可调环境变量

通过 fprintd 调试时，变量必须传给**实际加载驱动的 fprintd 服务进程**，仅在
`fprintd-enroll` 客户端前设置无效。可用 systemd 服务 drop-in 的 `Environment=`
配置，随后 `systemctl daemon-reload` 并重启服务；确认服务进程对转储目录/文件
有写权限（也检查服务沙箱限制）。帧、PGM、模板及校准块含生物特征数据，
**不要上传**，反馈时仅提供已脱敏且不含生物数据的诊断信息。

- `EGIS0575_ENGINE` — 仅选择**新录入**路径：未设置或为空默认 model-5 engine/v5；
  精确 `0` 选择 legacy/v3，精确 `1` 显式选择 v5，其他非空值告警后仍用 v5。
  验证按已存模板类型分派，无需为 v5 验证重新设置此变量，也不因设置 `0` 回退到
  legacy。不会自动转换、迁移或删除模板；旧 v1/v2 仍报 `DATA_INVALID`，仅由用户
  决定后手动删除并重录。两条路径均未完成安全验收。
- `EGIS0575_ENGINE_INPUT=raw|centered` — 仅影响后续 v5 新录入；默认 `centered`，
  使用 warm-background signed-centered 103×52 输入。新模板记录该策略，历史 version 5
  `(yaay)` 模板按 raw 读取。改变此变量不会转换已有模板。
- `EGIS0575_ENGINE_SAMPLES=8..20` — v5 新录入的样本目标，默认 10；型号 5 的
  Windows DLL 默认值和 WinBio 8..20 覆盖范围已有合成 pool/finalize 对拍，完整
  WinBio 注册表及总尝试策略仍未移植。
- `EGIS0575_ACTIVE_WIDTH` — 默认 103；本轮非默认宽度仅允许采集实验，
  enroll/verify 返回 `NOT_SUPPORTED`，v3/v5 固定默认几何（待验收）
- `EGIS0575_SKIP_CALIBRATION=1` — 跳过校准上传走 EH577 式初始化（已知会全零帧，仅 A/B 用）
- `EGIS0575_PGM_DEBUG_DIR` / `_LOG` / `_INTERVAL_MS` / `_CONTROL` — PGM 数据集采集
  （采集模式下驱动持续转储处理帧，enroll/verify 等动作不会完成——仅供
  无状态探测采集，配合 `_CONTROL` 指向的控制文件可暂停/恢复）
- `EGIS0575_FRAME_DUMP_DIR` — 原始 5356 字节帧转储
- `EGIS0575_LIVE_FRAME_PATH` — 实时帧写单个 PGM（看图用）
- `EGIS0575_VERIFY_DUMP_DIR` — 验证时转储 probe 与模板库特征数日志（离线匹配分析）
- `EGIS0575_DISABLE_STRETCH=1` — 关闭 stretch5 对比度增强
- `EGIS0575_ENROLL_SIM_THRESHOLD` — 仅 legacy/v3 的录入同点重复拒绝阈值（默认 650；
  0 关闭。标定见 [enroll-sim-calibration.txt](docs/enroll-sim-calibration.txt)）
- `EGIS0575_FINGER_SETTLE_MS` — 固定按压稳定窗，默认 250 ms。设为非空值时停用自适应检测。
- `EGIS0575_ADAPTIVE_SETTLE=1` — 仅 v5 验证，已有模板可用。检测到手指后，若至少
  3 帧在不少于 80 ms 内保持稳定，最早在 150 ms 提前做一次质量检查。若未命中且
  手指仍在，250 ms 起按原流程继续。有效帧仍计入 6 帧上限，判决仍要求同一对特征
  达到 5 票和 660 分。试用时请取消设置 `EGIS0575_FINGER_SETTLE_MS`。
- `EGIS0575_ENROLL_SELECT=1` — 仅 v5 新录入。从首帧通过质量检查起，同次按压最多
  看 3 帧，优先选有效特征分布更广的帧。正常抬指或处理帧时检测到 180 ms 窗口
  到期就提前收尾。每次按压最多推进一个阶段，可能增加录入等待时间。已有模板不变。
  详见[录入候选规则](docs/windows-enrollment.md#61-当前候选接纳与失败边界)。

  以上两个 v5 实验均为 Linux 本地策略，默认关闭，独立设置且只接受精确的 `1`。
  合成测试覆盖了选帧、模板回读和提前验证。实际解锁耗时与误拒、误受率仍需真机评估。

- `EGIS0575_VERIFY_FEEDBACK=1` — 仅 legacy/v3，本轮策略默认 **OFF**，仅精确 `=1` 显式
  启用实验性内存回授（真机验收未完成，不表示已安装版本具有该默认值）。
  同一 probe 必须对原始 `n_enrolled` 帧严格通过且自身 ≥365；完全重复帧
  （与顺序无关）不参与学习；原始录入帧不可被回授替代，不以其他 probe 的
  action 成功授权学习。不建议为未验收回授配置常驻服务。
- `EGIS0575_SECOND_CHANCE=1` — 仅 legacy/v3，本轮策略默认 **OFF**，仅精确 `=1` 显式开启
  低票加倍容差重匹配；不降 best 阈值。旧回放 36 运行救回 1 真/零冒充翻转
  仅为历史，对新管线/匹配器无效，也不是安全或 FAR 证明。
- `EGIS0575_ENGINE_RESCUE=1` — 仅 v5 verify，默认 **OFF**；保留实时 probe 图像并
  启用按 DLL 对拍的图像重采样/重描述 rescue。不改变录入存储，也不改变
  `5 votes / 660 score` 判决门；已有合成 DLL 对拍及有限本机检查，验收未完成，见
  [Local hardware checks](docs/windows-engine-pipeline.md#8-local-hardware-checks)。
- `EGIS0575_ENGINE_QUALITY=shadow|native` — 仅 v5，默认 **OFF**。`shadow` 计算
  model-5 原生图像分类但不改变接纳；`native` 用 class `3` 加现有基础防护替换
  v5 NBIS Stage-2 门。class 3 尚有适用域缺口，不能将 shadow 的帧级观测外推为
  整次 action 结果；这是实验性质量路由，不是活体检测或 FAR 证明。
- `EGIS0575_AGC=1` — 启用逐帧 AGC 强度闭环（默认关，实验性：
  `et5xx_fetch_dynamic_intensity` 移植，见
  [windows-agc-threshold.md](docs/windows-agc-threshold.md)。遥测字节搭
  采集表内既有包的便车，健康传感器读数 mid-range 时零额外流量；仅在
  读数钉死在 rail 时读 `60 12` 并写 `61 0f`/`61 12` 调档）
- `EGIS0575_AGC_71=1` — AGC 开启时额外把实测字节写进 `71` 检测参数块
  第 5 字节（默认关：实机 b0 读数 ~0x7f 与 pcap 实证的 0xb9/0xbe 不符，
  溯源未定，静态 0xb9 是已验证值）
- `EGIS0575_DEBUG_MAX_FILES` — PGM/原始帧转储的文件数上限（默认 5000，
  约 26 MB 原始帧；所有调试转储均为 0600 权限、目录 0700，因其含
  生物特征数据）

## 故障排除

- **指纹传感器从 USB 总线消失（`lsusb` 找不到）或完全无响应**：
  先保存工作并重启，再用 `lsusb -d 1c7a:0575` 检查。SF314-510G 用户在
  [Issue #4](https://github.com/cosct/libfprint-egis0575/issues/4#issuecomment-7912823129)
  报告普通重启即可恢复。如果仍找不到设备，可按机型说明彻底断电后冷启动。
  [protocol §8 第 7 条](docs/protocol.md) 记录的机器需要关机、拔掉适配器、长按电源键
  15–30 秒放电后再开机。该次故障还影响了同一 xHCI 控制器上的罗技接收器。
  复发防护自 v0.2.3-3 起内置（本包不再为 0575 标记 ID_AUTOSUSPEND）；
  另建议主机侧加 TLP `USB_DENYLIST="1c7a:0575"`（装了 TLP 的话，
  /etc/tlp.d/*.conf）与 /etc/udev/hwdb.d/ 覆盖条目（应对 systemd ≥262
  自带 hwdb 的同标记，本仓库 `scripts/` 暂无一键脚本，见 protocol §8
  第 7 条的四层防护清单）。
- **传输挂死/超时风暴**：`./scripts/reset-sensor.sh`（USBDEVFS_RESET，
  无需 root）。

## 目录结构

```
docs/     文档索引见 docs/README.md（中英双语，按板块组织）
libfprint/ 驱动源码（git subtree：upstream libfprint 完整历史 + drivers/egis0575/
          驱动与离线前处理模块，LGPL-2.1+）；构建目录 build-*/、builddir/ 不入库
scripts/  测试与数据采集工具（probe / 采集 / 分析 / 标定）
tools/    评测与对拍工具（egis0575-matcher-test / egis0575-feedback-eval /
          eval_bz3 三个 C 工具 make 构建；hwpoll.py、egis0575-engine-oracle.py、
          egis0575-preprocess-oracle.py 为 Python 脚本）
packaging/ 发布打包配置：aur/PKGBUILD（AUR 版本的权威来源）· deb/build-deb.sh ·
          rpm/libfprint-egis0575.spec —— release workflow 在打
          egis0575-v* 标签时调用，产物上传至 GitHub Release 并自动更新 AUR
PKGBUILD  本地开发打包（从工作树构建；AUR 版本见 AUR 仓库）
```

不随仓库分发的内容（体积或隐私原因）：`refs/`（六份第三方参考实现，自行
clone）、`datasets/`（指纹原始帧，生物特征数据）、`acerdrv/`（Acer 官方
Windows 驱动，版权归 EgisTec/Acer）。
