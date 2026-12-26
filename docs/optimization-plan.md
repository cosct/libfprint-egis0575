# EH575 当前优化计划与验收边界

本文件描述已发布版本 **`0.2.5-1`（tag `egis0575-v0.2.5`）** 及当前本地适配开发分支的实现现状与剩余验收边界。历史本地版本 `0.2.2-1.1` 曾报告异指 `verify-match` 误接受；当前尚无独立硬件/安全 FAR/FRR 验收，历史单机 `build-check` 观测保留在 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。本文件不把历史数字当作安全证明，也不把局部 DLL 移植宣称为完整 Windows parity。

## 本地适配基础（开发分支，未发布）

以下是 `feat/eh575-adaptation-foundation` 开发分支的新增实现，**不属于已发布的 0.2.5 包**，尚未合并发布、系统安装或进行真实 USB／安全验收：

- **驱动源码重构与模块边界**：全部 EH575 驱动文件收拢至 `libfprint/libfprint/drivers/egis0575/`；`egis0575.h` 报文表拆入 `egis0575-packets.h`；原 `egis0575.c` 的模板打包/校验、NBIS Stage-2 管线与 0600 调试落盘拆为 `egis0575-template.{c,h}`、`egis0575-stage2.{c,h}`、`egis0575-debug.{c,h}`；6 个离线前处理模块的公共整数/图像/Otsu/coherence helper 抽入纯头文件 `egis0575-preprocess-internal.h`；`libfprint-2.so` 零 `egis` 导出符号。
- **ACK／生命周期与 `fill_mean` 采集**：60/61、确认的 `62 67 03`、现有 63 和 73 回复按准确长度、`SIGE` 与 `[6] == 1` 校验；`[5]` 保留数据／轮询进度语义；64/72 只校 5356 字节原始数据，97 revision 与 71 的未知字段不套成功位。在零额外 USB 流量前提下，从已发送的 `CAL_PHASE_3[0]`（`62 67 03`）回复采集 `resp[9]` 作为 `calib[0x14FA]`（`fill_mean`），随 `SM_CAL_CHECK` 提交并在异常/fallback/清理路径严格清零。shutdown 保持 best-effort，单传输、取消排空与 200 次 per-claim 预算不变。
- **校准基础**：来源、VDM-only 有效性、本地数据 generation、硬件成功上传关联与 `fill_mean` 分开保存。v7 使用当次通过 AD80 的新校准块与三帧空闲读数，只在本次操作内缓存坏点表。原有模板保留原来的 fresh-read 与 fallback。没有新增磁盘缓存、专用 `85D0` 采集或测量值猜测。
- **离线几何与算术修复**：现有 extract/finalize 继续严格 308×154；新受限 geometry API 可离线验证 103×52 直接提取到 180×91，`engine_match` 同步拒绝混合尺寸，noise/structured 两组 payload 与 DLL 内部对拍 golden 一致；反相与垂直翻转作为独立纯图像步骤；块分类器平方溢出显式保留 DLL 32 位回绕（UBSan 通过）。
- **离线前处理、修复、质量、选帧与 profile（均未接入默认运行时）**：
  - `egis0575-preprocess.c`：三帧坏点 mask 基础门、`85D0` 6 字节 `0x26` 检测网格坏点避让搜索（`egis0575_p_adjust_detect_grid`，无解或零步长回退 `{0x06, 0x60, 0x05, 0x05, 0x2F, 0x06}`）、显式 mask／`fill_mean` 的统计与字节减最小值、整数 offset／Otsu／gain／contrast 和固定原生反相；全坏点报错不复制除零。
  - `egis0575-preprocess-corners.c`：独立 160×80 coherence 链，保留 `mean >= 245` 分支、32 位回绕与四角 8×8 分组。
  - `egis0575-preprocess-repair.c`：固定 103×52/window16，低层 API 使用 5357 字节 mask，校准 host 包装只读 5356 字节原 mask 并显式传入 padding。目标 B848 入口 `R10` 的位 32–39 决定初始 padding，真实取值未知。
  - `egis0575-preprocess-quality.c`：144×80 mode 0 的 `AD80` 质量模型（`egis0575_p_quality`）及 `78B4` VDM 手指检测门（`egis0575_p_vdm_finger_check`，`quality > 185`）。
  - `egis0575-preprocess-select.c`：`154E8` 脊线/占比检测（`egis0575_p_finger_check`）与 `A55C`/`A30C` 离线多帧选帧状态机（`egis0575_p_select_*`）。
  - `egis0575-preprocess-profile.c`：明确区分 `CAPTURE_SELECTED` 与 `BOOT` 两种单帧命名变换，提供外部质量（`egis0575_p_profile_apply`）与自包含 AD80（`egis0575_p_profile_apply_measured`）双入口；owned 工作副本成功后一次提交并 volatile 擦除，参数或分配失败不修改调用方存储。
- **空闲背景更新**：预热仍要求连续 3 帧合格。前 4 个有效空闲样本逐像素求平均，后续每个合格样本以 1/4 权重更新。持续误报按压时，恢复路径用通过空闲检查的新帧重建基线。`centered` 输入像素可能变化，识别率影响待真机对照。
- **录入定稿**：[PR #7](https://github.com/cosct/libfprint-egis0575/pull/7) 在写入新模板前丢弃图像外的特征和不在 `[0, 360)` 范围内的角度。过滤后少于 5 个有效特征的组跳过，所有组均被丢弃时录入失败。验证端对旧模板的检查保持不变。
- **离线回放**：`make -C tools check` 运行合成回归。v5/v6 通过 `--bg-avg` 启用背景平均，v7 固定平均。额外的 `egis0575-replay-nbis` 对 v7 使用真实 NBIS Stage-2，可在无模板时比较几何，详见[回放方法和结果](eh575-runtime.md)。
- **当前离线门禁与 DLL/C 对拍汇总**：
  - 普通与 ASan/UBSan 完整 `unit-tests` 均 **13/13** 通过；十组 EH575 单测另以显式泄漏检测与遇错停止直接运行全部通过；`EGIS0575_ENGINE_SAMPLES=8/10/20` 三档驱动回归、离线工具 `make -C tools check` 与 Python `egis_matcher.py --self-test` 全通过。
  - 3.7.2.1 UMDF DLL 真实机器码差分对拍（`tools/egis0575-preprocess-oracle.py`）：基础/角区/修复合并 **789 组 DLL 夹具 / 769 个 C 目标**一致（含修复 592/592、角区 48/48、中间 24/24、基础 105/105；20 组 sum/mean 仅对照独立参考，不计 C 覆盖；dense/all-one 1/2 轮超预算明确未覆盖；B848 动态比较为 0）、纯 `AD80` **18/18** 一致、纯 `154E8` **36/36** 一致、混合 profile **24/24**（含 3/3 自包含 measured 控制）一致。详细 RVA、整数规则、SHA 与复现命令见 [UMDF 校准与离线前处理](windows-engine-pipeline.md#10-3721-umdf-校准与离线前处理未发布)。

**后续实验**：[v7 两种几何、AD80 选帧、录入冗余与设备移除](eh575-runtime.md)已接入。v7 和同位置重试默认关闭。新增 15 个 Linux 完整短 ACK 样本，受控模拟另覆盖 [B848 56 组和标量算术 6 组](eh575-calibration-evidence.md)，独立于上面的原 oracle。`+9/+A` 的非零硬件测量来源仍缺。`AGC_71`、完整 Windows 冗余/学习、hardware detect、真实 USB 与睡眠恢复、[跨机型 FAR/FRR](eh575-acceptance.md)仍待验证。v3/v5/v6、默认 `centered`、实时特征下限 11 与 `660/5` 保持不变。

## 当前实现

- 采集：EH575 采用 press snapshot，原始帧为 103×52；当前驱动使用全宽 103 列。每 claim 的本地防护预算为 200 次读帧，计数跨 action 保留；仅成功的首次 claim 或 re-claim 清零，action reset 不重置该预算。这不是已证实的硬件读帧上限。
- 背景：有背景时使用 `ABS(value-background)>15` 检测变化，图像使用 `CLAMP(128+value-background,0,255)`；无背景时保留原值。启动需要连续 3 个低扩散空闲帧建立基线。
- 校准：每个新 action 运行完整的校准读取、复位、上传链。有效校准块只作为 `last_session_cal` fallback；模板内嵌校准和上一会话副本都要经过完整复位链和首帧检查。
- 图像质量与性能：3×3 中值使用固定比较和两行原始像素缓冲；p5..p99 stretch 使用 256 项查表，并复用直方图统计 stretch 后的 ridge pixels；grain 复用同一中值计算。像素与统计等价已有合成覆盖，grain/ridge/minutiae Stage-2 NBIS 门不变，不据此承诺端到端真机提速。Stage-2 失败帧继续轮询，不推进录入阶段，也不消耗下述连续拒绝候选预算。
- 新录入默认 v5：`EGIS0575_ENGINE` 未设置或为空时选择 v5；精确 `=0` 才选择 legacy/v3，精确 `=1` 显式选择 v5，其他非空值告警后仍用 v5。验证始终按已存模板类型分派；不自动转换、迁移或删除现有模板，也不在 v5 与 legacy/v3 之间自动回退。
- v3 legacy 路径：本地 tuple `(yaa(qqyay)ay)`，匹配门是旧路径的 `335/150` 族；旧 v1/v2 报 `DATA_INVALID`，仅由用户决定后手动删除旧录入并重录。录入同位置近似使用 `egis0575_m_score`，默认门 650，`EGIS0575_ENROLL_SIM_THRESHOLD` 可调，0 仅关闭分数门；另有与特征排列顺序无关的精确重复检查，分数门关闭时仍有效。
- v5 engine 路径：新模板使用 version 6 的 `(yyaay)`，第二个字节记录 engine 输入策略（`raw` 或默认的 `centered`）；历史 version 5 的 `(yaay)` 模板按 raw 输入兼容读取。新录入默认对 warm-background signed-centered 的 103×52 帧运行 model-5 engine，可用 `EGIS0575_ENGINE_INPUT=raw|centered` 做受控 A/B。验证门保持 `votes >= 5 && score >= 660`，达到该门的单个 probe 会立即成功收尾，未达到时最多收集 6 个 probe。v5 录入默认收集 10 个样本，`EGIS0575_ENGINE_SAMPLES` 可在 8..20 内覆盖；已通过提取和序列化的相似候选继续入池并记录 `highly-similar-pooled`，不会套用 legacy 的 650 门。达到样本数后调用 model-5 的 directed graph、priority/merge 和 170000-byte budget，输出合并后的一个或多个 feature group。该 pool/finalize 核心已用 pinned DLL 的合成夹具对拍；WinBio 的完整 `REDUNDANT_*`、总尝试状态和 AE/反馈持久化仍未移植。
- v5 matcher 已实现 Windows `FUN_18000ab80` 的普通分支和 `FUN_18000a6c0` 的图像重算 rescue：gallery 顺序最近/次近邻、完整 Hamming 距离配合 `115` 最佳距离门、`700/1024` 歧义门、碰撞替换、唯一 probe、角度/位置模式、未匹配扣分和重算描述子均有 DLL 合成对拍。驱动仅在验证期显式 `EGIS0575_ENGINE_RESCUE=1` 时保留 probe 图像上下文；默认 feature-record 路径不改变模板格式。
- v5 默认仍先运行 Stage-2 NBIS 门，再从同一 warm-background centered frame 运行 engine；设置 `EGIS0575_ENGINE_INPUT=raw` 可做 raw 对照。设置 `EGIS0575_ENGINE_QUALITY=shadow` 只观测原生质量分类，`native` 才以原生 model-5 class 3 替代 v5 Stage-2 门。两种开关都默认关闭。此前独立 build-check 的 shadow 检查中，5 张成功匹配帧全部为非 3 类，当前 native 规则会挡住这些帧，故暂停替换；这不是 0.2.4-2 或 0.2.5 的整次 action 识别率。Windows 原调用另有活动控制台会话条件，不能把 Linux 的无条件 class-3-only 门视为完整对齐。具体历史证据及限制见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。
- 录入选帧实验 `EGIS0575_ENROLL_SELECT=1` 只影响新录入的 v5 模板。第一帧通过质量检查后，同一次按压最多看 3 帧，处理帧时检查 180 ms 的窗口。优先比较有效特征的空间覆盖，再按饱和像素数、Stage-2 噪点和有效特征数择优。只把一个候选交给现有入池流程，见[录入候选规则](windows-enrollment.md#61-当前候选接纳与失败边界)。
- 自适应稳定检测 `EGIS0575_ADAPTIVE_SETTLE=1` 只用于 v5 验证。驱动把原始帧与本段起始帧比较，要求平均绝对差不超过 4，差值大于 15 的像素占比不超过 1%。达到至少 3 帧、跨度至少 80 ms 后，最早在检测到手指 150 ms 时做一次提前质量检查。有效 probe 计入原有 6 帧上限。手指仍在且未命中时，从 250 ms 起按原流程继续。`EGIS0575_FINGER_SETTLE_MS` 非空时固定窗口优先。
- 两项都是 Linux 本地实验，默认关闭，独立开启。时间参数从驱动观察到相应帧的时刻起算，端到端延迟还包括设备初始化、采集和匹配。
- 两条录入路径各使用本地连续拒绝候选预算 4：Stage-2 通过后的候选因本路径特征数量、去重、engine 提取或序列化检查失败而拒绝时，不入池、不推进阶段；前三次报 `FP_DEVICE_RETRY_GENERAL`，第四次以 `FP_DEVICE_ERROR_GENERAL` 结束录入，绝不强制接纳，接纳候选后清零。v5 的相似入池记录为 `highly-similar-pooled`，不消耗拒绝预算。v5 另记录 `attempts`（进入 candidate helper 的 post-Stage-2 候选数）和 `pooled`（当前 payload 池数）诊断字段；它们不是 Windows `MAX_ENROLL_TRY`、WinBio `CurrentEnrollNum` 或完整 `REDUNDANT_*` 状态的等价物。
- feedback、second chance、AGC 默认关闭，只能由精确环境变量 `=1` 显式打开。
- 电源和生命周期：EH575 禁用 runtime autosuspend；捕获结束有 shutdown；cancel、close、校准超时和长时间轮询有边界处理。

## 近期已完成

- Windows 型号 5 提取链已在 `libfprint/libfprint/drivers/egis0575/egis0575-engine.c` 逐函数移植，并有合成 golden vectors。
- issue #1 中发现的双向背景差分和 signed remap 已进入当前驱动。
- PR #3 的跨 action 校准 reset/fallback 方向已进入当前驱动。
- v5/v6 payload 解析已有尺寸、通道、记录长度、特征数量、版本、坐标和取向校验。合法已存 gallery group 的解析下限为 5 条 feature records，合成测试覆盖 5..10-record 回读；实时 engine 候选/probe 质量下限仍为 11，验证仍为 660/5。0.2.5 兼容历史 v5（raw）与 legacy/v3，但降回 0.2.3 可能不能读取新 v6；不要求自动迁移、删除或重录已有可读模板。
- 录入不可用/重复候选使用上述连续拒绝上限；Stage-2 轮询失败不计入该预算。
- v5 verify 在任一有效 probe 对 gallery 达到 `votes >= 5 && score >= 660` 时逐帧成功收尾。已开始的按压回合若抬指或在收到帧时触发 1400ms 回合超时：存在至少一个有效 probe 但没有通过 pair 时为 `NO_MATCH`（包括零票/低票）；没有有效 probe 时为 `RETRY`。真正尚未开始接触的 idle verify 保持等待。该 1400ms 检查不是包含 USB、校准和关闭的全 action deadline。
- 每个有效 probe 与各 gallery 仅匹配一次，提前成功、最终判定和日志共用同一组分数与票数。probe 特征和可选的 rescue 图像在当前帧匹配后擦除。取消或异常后的 gallery、匹配记录和汇总状态会在下一次非 VERIFY action 前清理。
- v5 默认在 Stage-2 通过后才准备 103×52 的 engine 输入。`shadow` 和 `native` 模式下，分类和特征提取复用同一帧的输入。驱动在质量检查拒绝该帧或特征提取结束后立即擦除这份缓冲区。
- v5 engine 的 success/no-match/retry 已抽成纯 verdict 规则并有边界测试；所有 pair 的最大 votes 独立于最高 score pair 记录。普通 v3 的 335/150 判决仍是另一套路径。
- 首按就绪只在 3 帧空闲背景预热完成后报告 `finger-needed`；接触/抬指用统一 `finger-present` 状态转换，避免收尾时短暂要求再次按压。无有效 probe 的快速抬指/超时给 retry，已开始且有有效 probe 的未命中按上述规则收尾。cancel/close 的 shutdown、单次排空、延迟状态清理与旧循环跨 action 清理已有合成生命周期覆盖，不代表所有硬件故障已验收。

## 录入候选可观测性（当前主实现）

`Enroll candidate:` 记录决策。以下为 v3/v5 默认路径；[v7 实验](eh575-runtime.md)按完成的窗口计 `candidate`，接触确认失败和入选后处理失败另记 `profile-down-failed` 与 `profile-repair-failed`。开启 `EGIS0575_ENROLL_DIVERSITY=1` 后，同位置候选改为 `same-spot` 并要求重试。

- `stage` 记录当前录入进度。legacy 共 12 阶段，v5 默认 10 阶段，按实际配置显示总数。`candidate` 统计本阶段累计评估的帧数，包括未通过质量检查的帧。选帧时 `Enroll selection:` 单独记录窗口内的选中帧序号和帧数，窗口提交只计一次 `attempts`。
- 原因：`reason=stage2-reject/features-low/features-high/exact-duplicate/same-spot/highly-similar-pooled/engine-extract-failed/engine-match-failed/serialize-failed/accept`。`features-high`、`exact-duplicate` 适用于 legacy；`highly-similar-pooled`、`engine-extract-failed`、`engine-match-failed`、`serialize-failed` 适用于 engine。v5 的同位置 helper 现在用于区分相似入池诊断与真正失败；相似候选仍推进阶段。
- 质量：`stage2=accept/retry`、`grain` 百分比、`ridge` 像素数、NBIS `minutiae` 数、p5..p99 `stretch` 端点；另记 `features` 和适用时的 engine `binarize` status。未提取或不适用的值为 -1；binarize status 是观测字段，不是新增质量门，也不能据此声称与 DLL 原生质量等价。
- `match_score`、`threshold`、`pairs`、`matched_stage` 记录当前路径的重叠分、门限、对应配对数与重叠阶段（1 起，0 表示未记录匹配）。v5 数值来自 DLL 对拍的 `ab80` matcher，same-placement 门使用 `score >= 240`、`votes >= 2`、平移严格小于 20 像素、旋转严格落在 0° 附近；它不是 legacy 的 650，也不是 v5 验证的 660/5。尚未评估时的零值也不是候选独立性的证明。
- 预算：`rejects=N/4` 是本路径连续拒绝计数。v3/v5 轮询时的 `stage2-reject` 只增加评估计数，v7 选定的单帧未过 NBIS 则计一次拒绝。`accept` 在清零预算后记录，第四个连续被拒候选终止录入。

该诊断不转储原始图像或描述子，但指标仍可能敏感，不能宣称匿名或隐私无风险；其他独立调试转储功能不由此关闭。

历史 `enroll-sim-calibration.txt` 的 23 次按压 / 130 帧仅对应旧 legacy 数据集：同按压 312 对的 p10=1889，同指跨按压 39 对最大 642，650 对后者误拒 0/39。它不是当前 matcher 的安全证明，不是真实 FAR/FRR，更不是 v5 重叠分或两个 650 同尺度的标定。

本地实现见 `libfprint/libfprint/drivers/egis0575/egis0575.c` 的 `log_enroll_candidate`、`enroll_observe_stage2`、`enroll_reject_candidate`、`enroll_frame_is_usable`、`collect_enroll_frame`、`engine_prepare_enroll_candidate` 和 `engine_frame_too_similar`。动态阶段 API 见 `libfprint/libfprint/fpi-device.c`。Windows 观察及差异见 [windows-enrollment.md](windows-enrollment.md) §3/§6。

## 下一步

1. **采集质量可观测性验收**：在授权真机回归中核对上述录入原因、每阶段 Stage-2 评估计数和连续拒绝预算；结合已有 engine 的 probe/gallery 数、best score/votes 诊断定位失败，不改变门限，也不因新增日志就宣称真机验收完成。
2. **分别验证两项默认关闭实验**：先用同一份 v5 模板对比固定和自适应等待，记录从首次检测到手指到结果返回的中位数、p95 和重试次数；再固定验证策略，用分别录入的模板比较选帧开关对录入耗时、重试和跨按压识别的影响。保持质量和匹配门限一致，使用独立按压，分开记录居中和偏移情况。
3. **真实设备与安全验收（仍待完成）**：先在可读写的空闲设备上核实 `73` 上传和三帧预热，再对两种 v7 几何分别录入并按[验收计划](eh575-acceptance.md)独立测试。历史本机记录见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)，已有 54 组会话的离线选帧结果见[几何对照](eh575-runtime.md#两种几何的离线对照)。现有记录不能用于跨机型 FAR/FRR 结论。原始帧和模板不入仓库，统计分享前仍需审查。

## 安全约束

- 不降低 `660/5`，不通过“所有输入拒绝”伪造修复。
- 不默认开启 feedback、second chance 或 AGC。
- 不把历史 335/150/650、单机样本或旧 feedback 回放当作当前安全证明。
- 不读取、迁移或自动删除用户模板；不修改 PAM。
- 合成测试证明代码路径，不证明真实 FAR/FRR。

## 可复现门禁

无设备环境至少运行：

```sh
meson setup build-ci libfprint \
  -D introspection=false -D doc=false -D installed-tests=false \
  -D gtk-examples=false
meson compile -C build-ci
meson test -C build-ci --no-rebuild --suite=unit-tests --list \
  egis0575 egis0575-matcher egis0575-engine egis0575-quality \
  egis0575-preprocess egis0575-preprocess-corners \
  egis0575-preprocess-repair egis0575-preprocess-quality \
  egis0575-preprocess-select egis0575-preprocess-profile
meson test -C build-ci --no-rebuild --suite=unit-tests --print-errorlogs
make -C tools check
python3 scripts/egis_matcher.py --self-test
```

CI 在普通构建和 sanitizer 构建中都先检查十组 EH575 测试是否属于 `unit-tests`，再运行完整的单元测试套件；sanitizer 阶段另直接执行十组，避免 Meson setup 覆盖显式泄漏检测和遇错停止设置。`v5-match-once-miss` 和 `v5-match-once-hit` 用三组模板验证每对特征只匹配一次，分别覆盖六帧均未命中和首帧命中。`median-windows` 和 `stage2-pixels` 用插入排序作为参考，对照 512 种二值窗口和 16 组合成图像的像素及质量统计。`stage2-input` 用合成条纹图运行 NBIS，检查默认模式与 `shadow` 的质量统计和交给特征提取的输入是否一致。`quality-optin-routing` 覆盖拒绝帧清理、连续帧更新以及录入和验证使用不同输入策略的情况。

`/egis0575/selection/complete` 用重复的合成纹理完成多次按压、抬指、特征提取、合并、模板回读和验证。可控时钟下，默认 NBIS 质量检查在检测到手指 150 ms 时通过，随后同一图案匹配成功。`/egis0575/verify/adaptive-*` 另测局部移动、提前检查失败、6 帧上限和跨操作清理。这些用例验证状态与时序，真实按压的识别率和耗时仍需实测。

可选的性能测试使用 208×104 合成图像，每轮预热一帧后计时 100 帧。计时包含输入复制、3×3 中值去噪、对比度拉伸和脊线、噪点统计，不含 USB 采集、NBIS 细节点提取和特征匹配。对比时固定编译选项和 CPU 核心，多轮取中位数并核对校验和。CI 不设耗时门限。

```sh
EGIS0575_DISABLE_STRETCH=0 ./build-ci/tests/test-egis0575 -m perf -p /egis0575/perf/stage2-pixels
```

introspection/umockdev 回放、真实 USB、fprintd 全链路和安装后包验证属于独立环境，当前不由合成门禁替代。
