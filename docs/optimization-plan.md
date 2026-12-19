# EH575 当前优化计划与验收边界

本文件描述**本次发布版本 `0.2.5-1`（tag `egis0575-v0.2.5`）**的实现与剩余验收；尚无此版系统安装后的独立硬件/安全验收。当前用户已安装 `0.2.4-2`，反馈体验不错，但成功/未命中日志没有逐次身份标签，仅属本机有限体验检查，不是 FAR/FRR 或安全验收。

此前独立 `build-check` 检查时主机为 `0.2.2-10`、`0.2.3` 尚未系统安装且系统库/PAM 未改动；这些历史记录保留在 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)，不能当作当前状态。本文件不把历史单机数字当作安全证明，也不把 Windows DLL 的局部移植写成完整 parity。发布门禁与实际包验证边界见下文；发布后的 Windows 3.7.2.1 研究和本地适配另列下一节，不视为已发布版本功能。

## 本地适配基础（未发布）

以下是 `feat/eh575-adaptation-foundation` 工作树的新增实现，不属于已发布 0.2.5 包，
未提交、推送或系统安装，也未进行真实 USB／安全验收。

- **ACK／生命周期**：60/61、确认的 `62 67 03`、现有63和73回复按准确长度、SIGE与
  `[6] == 1` 校验；`[5]` 保留数据／轮询进度语义。64/72只校5356字节原始数据，
  97 revision与71的未知字段不套成功位。校准索引、初始化时间及上传generation在成功
  完成后更新；shutdown保持best-effort，独立AGC保留降级策略。单传输、取消排空与200次
  per-claim预算不变。
- **校准基础**：来源、VDM-only有效性、本地数据generation和硬件成功上传关联分开保存；
  reclaim/close撤销硬件关联但不冒充数据失效。保留原有fresh-read与fallback，只擦除
  本驱动拥有的内存；没有新增采样、磁盘缓存或运行时mask／12标量的近似实现。
- **离线几何**：现有extract/finalize继续严格308×154；新受限geometry API可测试
  103×52直接提取到180×91，拒绝混合尺寸。noise/structured两组payload与此前DLL内部
  对拍golden一致；这不是完整WinBio入口验证。反相与垂直翻转仅作为独立纯图像步骤。
- **算术修复**：新增原生几何的结构图在UBSan下暴露块分类器平方溢出，现显式保留
  DLL的32位回绕再进行有符号运算。旧与新增golden不变，不降低质量或匹配门。
- **离线前处理基础**：独立纯函数实现三帧坏点mask基础门、显式mask／VDM输入的
  统计与字节减最小值、整数offset／Otsu／gain／contrast和固定原生反相。全坏点
  返回明确错误且不修改输入，不复制厂商除零；不调用TLS、USB或默认驱动状态机。
- **基础DLL对拍**：3.7.2.1 UMDF DLL真实机器码的125组合成夹具通过，其中六个
  已移植pixel阶段105组与实际C的标量／全部像素一致，C API均成功；另20组sum／mean只
  对照独立参考，不计作C移植一致。mask和statistics是显式输入的静态纯步骤抽取，
  不假称85D0／7D04完整入口对拍。详细RVA、整数规则和缺口见
  [UMDF校准与前处理](windows-engine-pipeline.md#10-3721-umdf-校准与离线前处理未发布)。
- **角区与中间对拍**：独立160×80 coherence链保留mean245分支、32位回绕及四角
  8×8分组；48组真实7A34偏置／全部像素与C一致。另12组面积缩放的12800像素、
  12组四score逐项对拍通过，不把14E80分类返回值当成C成功码。合并197个DLL夹具
  与177个实际C目标又独立复现通过；20个sum／mean仍不计C覆盖，完整profile仍未验证。
- **第一阶段门禁**：普通与ASan/UBSan unit-tests均7/7；driver 298项、engine 56项，另以
  显式泄漏检测/遇错停止直接运行两组并通过。8/10/20样本配置、129项离线工具检查、
  Python策略及5组Deb元数据检查通过；本机无dpkg/dpkg-deb，相关本地检查跳过，未重新
  执行本轮Ubuntu实际安装门禁。
- **基础／角区阶段门禁**：加入两组离线前处理后，普通与ASan/UBSan unit-tests均9/9；
  基础57项、角区20项、driver298项和engine56项通过。六组EH575另直接运行显式
  ASan/UBSan／泄漏检测／遇错停止，全部通过；8/10/20 samples的298项driver回归、
  129项offline工具、Python策略和5组Deb元数据通过。dpkg／dpkg-deb本地检查仍跳过；
  introspection／umockdev回放未运行，没有本轮系统安装或真实USB验收。
- **离线修复基础**：新repair模块固定103×52/window16，三个低层API统一5357-byte
  mask，校准包装仍只读5356-byte原mask并显式传入padding。保留packed-mask回绕门、
  encoded方向、插值边界、同轮即时mask2和0/1/2轮未修复数量；不执行B848未初始化
  全入口。工作副本完整擦除，固定5408-byte栈帧且无heap allocation。
- **修复阶段门禁**：新79项数学单测通过；普通与ASan/UBSan完整unit-tests均10/10，
  七组EH575另直接显式ASan/UBSan／泄漏检测全部通过，8/10/20 samples各298项通过。
  129项offline工具、Python策略和五组Deb元数据通过，dpkg／dpkg-deb仍本地跳过。
  新repair DLL／C对拍592/592一致（pixels124、direction52、interpolate416），比较
  标量、全部image和含显式padding的mask；42项API负控、20项cal host C-only控制通过。
  合并789个DLL夹具／769个C目标又独立复现通过，旧197/177和默认125/105结果SHA不变。
  20个sum／mean仍不计C覆盖；dense／all-bad极端情况不在通过计数，all-one1/2轮实际
  budget-stop明确未覆盖，不放宽保护。B848动态比较为0，完整profile／硬件验收仍未做。
- **单帧离线profile、AD80质量与A55C/A30C选帧**：明确区分CAPTURE_SELECTED与BOOT，前者从7D04前的已选原始
  帧开始，后者取全图min且保留quality<60跳增强、仍flip的顺序。只接受显式mask／
  fill_mean／padding／33920投影，不引入full VDM逐像素输入。另已移植UMDF 3.7.2.1的
  纯`AD80`质量模型（144×80 mode 0，`egis0575_p_quality`）、自包含变体`egis0575_p_profile_apply_measured`、
  纯`154E8`脊线/占比检测（`egis0575_p_finger_check`）和`A55C`/`A30C`离线多帧选帧状态机
  （`egis0575_p_select_*`）。另已闭合`fill_mean`（`62 67 03`的`resp[9]`）、`78B4` VDM手指门与`85D0`
  三帧硬件采样序列的静态证据。owned工作副本成功后一次提交并擦除，错误保持caller不变。
  B848未初始化入口、运行时硬件采样及新运行时模板仍未接入，不能把profile标记当v7。
- **当前离线门禁**：新6项select、13项AD80与69项profile单测通过（含混合reference golden）；
  基础模块58项、角区20项、修复79项。普通／ASan/UBSan完整unit-tests均**13/13**，十组EH575直接
  显式泄漏检测全部通过，8/10/20 samples各298项通过。纯`154E8` **36/36**、纯`AD80` **18/18**
  DLL／C对拍全部一致；24/24混合profile（含3/3自包含measured控制）与旧789/769原结果SHA精确复现，
  不追加成完整wrapper parity。

尚未接通新的Windows运行时输入或v7模板。基础mask／整数pixel规则和角区静态
链路现已闭合。两个Windows标量的fresh-object清零／cache覆盖路径现已查明，但
非零硬件测量来源仍缺；Linux运行时mask采样／缓存来源、B848坏点修复padding的
可重现状态也未闭合，不能从VDM猜值或用近似插值补上。运行时的新profile输入须先
完成这些边界；离线命名profile只组合明确提供的单帧输入，不撤销运行时限制。
v3/v5/v6和默认raw/centered路径保持不变。
当前没有来源可追溯的Linux实机ACK正向夹具，合成SIGE回复不能替代硬件兼容性验证。
AGC_71、完整录入冗余/学习、hardware detect与电源恢复仍需单独研究，不因离线测试
通过而开启或宣称Windows parity。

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

统一 debug 行 `Enroll candidate:` 仅记录观测，不改变门限、legacy 的 12 阶段、v5 的 10（可配置 8..20）样本目标或候选池策略：

- `stage` 记录当前录入进度。legacy 共 12 阶段，v5 默认 10 阶段，按实际配置显示总数。`candidate` 统计本阶段累计评估的帧数，包括未通过质量检查的帧。选帧时 `Enroll selection:` 单独记录窗口内的选中帧序号和帧数，窗口提交只计一次 `attempts`。
- 原因：`reason=stage2-reject/features-low/features-high/exact-duplicate/same-spot/highly-similar-pooled/engine-extract-failed/engine-match-failed/serialize-failed/accept`。`features-high`、`exact-duplicate` 适用于 legacy；`highly-similar-pooled`、`engine-extract-failed`、`engine-match-failed`、`serialize-failed` 适用于 engine。v5 的同位置 helper 现在用于区分相似入池诊断与真正失败；相似候选仍推进阶段。
- 质量：`stage2=accept/retry`、`grain` 百分比、`ridge` 像素数、NBIS `minutiae` 数、p5..p99 `stretch` 端点；另记 `features` 和适用时的 engine `binarize` status。未提取或不适用的值为 -1；binarize status 是观测字段，不是新增质量门，也不能据此声称与 DLL 原生质量等价。
- `match_score`、`threshold`、`pairs`、`matched_stage` 记录当前路径的重叠分、门限、对应配对数与重叠阶段（1 起，0 表示未记录匹配）。v5 数值来自 DLL 对拍的 `ab80` matcher，same-placement 门使用 `score >= 240`、`votes >= 2`、平移严格小于 20 像素、旋转严格落在 0° 附近；它不是 legacy 的 650，也不是 v5 验证的 660/5。尚未评估时的零值也不是候选独立性的证明。
- 预算：`rejects=N/4` 是本路径连续拒绝计数。`stage2-reject` 只增加 Stage-2 评估计数，不消耗该预算；`accept` 在清零预算后记录。第四个被拒候选终止录入，不存在“拒绝四次后照收”。

该诊断不转储原始图像或描述子，但指标仍可能敏感，不能宣称匿名或隐私无风险；其他独立调试转储功能不由此关闭。

历史 `enroll-sim-calibration.txt` 的 23 次按压 / 130 帧仅对应旧 legacy 数据集：同按压 312 对的 p10=1889，同指跨按压 39 对最大 642，650 对后者误拒 0/39。它不是当前 matcher 的安全证明，不是真实 FAR/FRR，更不是 v5 重叠分或两个 650 同尺度的标定。

本地实现见 `libfprint/libfprint/drivers/egis0575/egis0575.c` 的 `log_enroll_candidate`、`enroll_observe_stage2`、`enroll_reject_candidate`、`enroll_frame_is_usable`、`collect_enroll_frame`、`engine_prepare_enroll_candidate` 和 `engine_frame_too_similar`。动态阶段 API 见 `libfprint/libfprint/fpi-device.c`。Windows 观察及差异见 [windows-enrollment.md](windows-enrollment.md) §3/§6。

## 下一步

1. **已完成：0.2.5 发布前合成门禁复核**。现有测试覆盖 v5/v6 payload round-trip、版本与输入策略分派、截断、错误 header/尺寸/通道/count、坐标/取向、合法 5..10-record group 回读，以及短 probe 的 no-match/retry 收尾；cancel/dispose、close 排空与旧循环跨 action 清理也已有用例。0.2.5 发布前普通和 ASan/UBSan `unit-tests` 均 7/7 通过，8/10/20 samples 的整套 driver 回归均通过；这些不再列为待补。0.2.5 的原生包构建及 Ubuntu 软件安装已由 CI 验证；本地适配未重新打包，真实 USB 故障仍是独立验收。
2. **采集质量可观测性验收**：在授权回归中核对上述录入原因、每阶段 Stage-2 评估计数和连续拒绝预算；结合已有 engine 的 probe/gallery 数、best score/votes 诊断定位失败，不改变门限，也不因新增日志就宣称真机验收完成。
3. **分别验证两项实验**。先用同一份 v5 模板对比固定和自适应等待，记录从首次检测到手指到结果返回的中位数、p95 和重试次数。再固定验证策略，用分别录入的模板比较选帧开关对录入耗时、重试和跨按压识别的影响。保持质量和匹配门限一致，使用独立按压，分开记录居中和偏移情况。
4. **真实设备验收（仍有限）**：当前 `0.2.4-2` 已系统安装且用户反馈体验不错，但日志没有逐次身份标签，不是 FAR/FRR 或安全验收；本次 `0.2.5-1` 尚无系统安装后的独立硬件/安全验收。此前独立 build-check 用 v5 模板检查默认路由、shadow、rescue 开启与取消收尾，属于 [历史限定结果](windows-engine-pipeline.md#8-local-hardware-checks)，当时未替换系统库或改动 PAM。新版安装后集成、跨设备、身份标注评估与同序 rescue 关闭对照仍缺；用户暂保留默认配置、不继续开关实验。native 替换因历史 shadow 分歧暂停，AGC 未验证，两项新实验也没有真机收益结论。后续硬件检查须另获授权，Windows 3.7.2.1 适配研究见本地未发布边界。原始帧和模板不入仓库，统计分享前仍需审查，不能保证匿名。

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
