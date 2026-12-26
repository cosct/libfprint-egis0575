# 四份实现对比与 EH575 驱动架构决策

> **安全 / SECURITY：历史误接受报告优先于旧结论。** 历史本地版本 `0.2.2-1.1`
> 曾报告不同/未录入手指返回 `fprintd verify-match`；确切根因未证实，不应依赖旧版
> 或未经安全验收的构建作为唯一认证方式，请保留密码备用。本警告取代旧版“研究收官/KDE 级/安全已验证”
> 等全局结论；当前已发布版本为 `0.2.5-1`（开发分支另含未发布的 Windows 3.7.2.1 离线前处理适配），
> 尚无系统安装后的独立硬件/安全 FAR/FRR 验收。历史本机检查记录统一保留在
> [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。
>
> **当前边界**：默认新录入为 model-5 engine（v6 模板、`centered` 输入、`660/5` 判决门）；
> legacy/v3（`335/150/650`）保留兼容读取；离线前处理与全部实验开关
> （rescue、shadow/native、AGC、feedback、second chance、enroll-select、adaptive-settle）
> 均默认关闭，默认 NBIS Stage-2 与 250ms 稳定窗不变。本文保留
> [cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575)
> （`libfprint/` 子树）的历史决策链，不构成安全或完整 Windows parity 验收。
> [English version](comparison.en.md)

## 1. 架构总览

| 维度 | topni1 egis0575 | Animeshz patch (2021) | championswimmer egis0577 (b19955e) | python |
|---|---|---|---|---|
| libfprint 类 | `FpImageDevice` | `FpImageDevice` | **`FpDevice`（纯设备）** | 无（open-fprintd D-Bus） |
| 扫描模型 | swipe（10 帧拼接） | swipe（8 帧） | **press（单帧/触按）** | press（单帧） |
| 匹配算法 | NBIS Bozorth3（bz3=15） | NBIS Bozorth3（bz3=15） | 自研 NCC（12 帧模板库） | OpenCV |
| 初始化 | 校准读+上传（5 相位） | PRE_INIT/POST_INIT 表 | PRE_INIT/POST_INIT 表 | 独立第三套序列 |
| 真机状态 | EH575 可用（精度差） | 未完成 | EH577 可用（enroll/verify/KDE 解锁） | 半稳定 |

**本驱动** = championswimmer 的 press 架构基座 + topni1 的校准初始化 +
EH575 协议表 + Windows 引擎 matcher 移植（§6）。

## 2. 为什么 swipe 模型精度差

1. 传感器 103×52，swipe 条带之间靠运动估计拼接——小条带的运动估计误差
   被放大，拼接图畸变直接摧毁 minutiae 提取
2. Bozorth3 在如此小的图像上本来就不可靠（EH577 作者实测结论：NBIS
   unusable，匹配分数不稳定）
3. swipe 要求用户"长划整个指尖"，笔记本电源键大小的传感器上体验极差，
   划得快/慢/歪都影响成帧

## 3. 移植自 EH577 的机制与本轮待验收变更

### 采集（新 action 初始化与同 action 轮询/重 arm 分开）
- PRE_INIT(29) → POST_INIT(18) 是 EH577/旧路线；当前每个新 action 保存旧
  有效块为 `last_session_cal` fallback，再完整 reset/poll/read/reset/upload
  （protocol.md §4A/§4C），不再启动即缓存重传，也不是每次 poll 重读校准
- claim 回收：当前 claim 的累计读帧达到本地防护预算即 release+re-claim，
  仍可能仅重传校准（EH575 为 200 帧/claim，§7 第 1 条）。计数跨 action 保留；
  仅成功的首次 claim 或 re-claim 清零，action reset 不重置该预算
- 启动加固：claim 后 settle 150ms；首包超时 → claim 回收重试 ≤2 次 →
  干净失败；超时统一 2000ms

### 指纹在检（软件）
- 暖背景基线：本轮要求连续 3 个完整、非均匀且 std<10 的空闲帧
  （BACKGROUND_WARMUP_FRAMES=3）；4 秒期限内未取得则干净失败并提示抬手重试。
  stuck-presence 超过 4 秒仍不得吸收结构化帧，继续等抬手/空闲基线，不能靠
  超时“学成背景”（待回归）
- 基线滚动更新：仅合格的“无指”帧覆盖；刷新门 std<10（EH577 的
  raw<200 门在 EH575 永假）
- 判据：`calculate_finger_heuristics` 有背景时取 `ABS(val-bg)`，无背景
  保持原值；仅 `>15` 的像素参与 coverage/intensity。三门仍为 coverage
  ≥18% 且 intensity ≥10 且 raw_finger_pixels ≥800；原 EH575 数据集的
  干净边界为历史结果，不代表本次改动已真机复验（protocol.md §6）

### 每触按（turn）状态机
- 默认固定 settle 仍为 250ms（旧值 400ms），turn 超时仍为 1400ms，按压回合的
  收尾在抬指或帧回调中检查。已包含的 `EGIS0575_ADAPTIVE_SETTLE=1` 实验默认关闭，
  仅用于 v5 verify；固定非空 `EGIS0575_FINGER_SETTLE_MS` 优先，不启用自适应
- **默认路径（选帧关闭）**中，通过质量检查的帧立即交给后续候选处理（fast exit）；
  未通过的帧直接丢弃，在 turn 窗口内持续重试直至超时。显式
  `EGIS0575_ENROLL_SELECT=1` 的 v5 新录入则在同次按压窗口内择优，只提交一个候选，
  不会逐帧立即提交，也不修改已有模板；该实验已包含但默认关闭
- 录入阶段每次 accepted 后置 waiting_for_lift 状态位，直到检测到真实
  抬手才 re-arm（事件式封锁，非定时）
- 幻影在检：4 秒 stuck-presence 看门狗不等于可无条件更新背景，恢复须受上述门约束
- 本轮录入策略：legacy/v3 的低特征/同点重复候选不推进阶段；前三次连续拒绝提示重试，
  第四次失败，绝不强收。v5 默认目标为 10 个样本（可用 `EGIS0575_ENGINE_SAMPLES`
  覆盖 8..20），通过 engine 特征/序列化检查的高相似候选继续入池并推进阶段，达到目标
  后执行 directed pool/finalize；真正提取、比较或序列化失败才拒绝。legacy/v3 匹配双方须
  11..120 特征；v5 的边界见 windows-enrollment §6.1
- v5 验证在任一有效 probe 对 gallery 同时达到 `votes >= 5 && score >= 660`
  时立即成功收尾，否则最多收集 6 个 probe。已开始的按压回合在抬指或帧回调
  检查到 1400ms 回合超时时收尾：有有效 probe 但无通过 pair（含零票/低票）
  为 `NO_MATCH`，没有有效 probe 才为 `RETRY`；尚未接触的 idle verify 继续等待。
  1400ms 不是整个 action 的总期限

### 图像处理管线（顺序）
1. 全宽 103×52（EH575 无死区，§4 决策 2）
2. 暖背景中心化（`CLAMP(128+val-bg,0,255)`；无背景时保持原值，
   替代旧单边截断 `val > bg+2 ? val-bg : 0`，保留亮/暗两侧脊线信号）
3. 复制各行末像素，将宽度 pad 到 4 的倍数（104）→ `fpi_image_resize` 2x → 208×104
4. 3×3 中值降噪（去高频噪点，保边缘）
5. stretch5 对比度拉伸：p5..p99 → 20..245
6. 默认 Stage-2 NBIS 质量检查（全部通过才接受；v5 显式 native 试验路由除外）：
   - grain < 6.000%（中值滤波残差 >25 的像素占比，×1000 存储）
   - 0 < minutiae < 10（NBIS get_minutiae；上限防噪点制造假细点）
   - ridge pixels > 4000（阈值 180 以下计为脊线）
   - 历史真手指通过率 86%（48/56），失败帧均为 minutiae=0（糊帧正确拒绝）；
     本轮背景/padding 修复后的通过率待重新评估。仅 v5 显式 `EGIS0575_ENGINE_QUALITY=native`
     时以 model-5 class 3 加基础防护替代此门；`shadow` 只观测，两个模式都默认关闭，
     不代表真机质量或安全验收

## 4. EH575 历史移植决策（安全策略重新验收）

| 决策点 | 结论 | 依据 |
|---|---|---|
| 基座架构 | championswimmer press | 唯一在真实小图传感器上验证可用的采集路线 |
| 初始化 | **topni1 校准流程（必须）** | 真机验证：无校准 → 全零帧（protocol.md §4B） |
| 有效宽度 | **103 全宽，无死区** | 600 帧列活跃度分析定案；EH577 的 33 列死区在 EH575 不存在 |
| swipe/press | press | §2 |
| claim 配额/回收 | 移植，配额放宽到 200 | 防死锁；更激进会挂死固件（§7） |
| settle/turn 时序 | 默认 250/1400ms（旧值 400/1400ms） | 默认时序不变；adaptive settle 仅为默认关闭的 v5 verify 实验，固定非空 settle 优先 |
| Stage-2 质量检查 | 移植 + EH575 数据集重调 | 旧管线通过率 86%；新管线待评估 |
| 匹配器 | v5 DLL 逐函数移植；legacy/v3 为系数方案加互为唯一最近邻 | 两条路径不同；§6 历史小样本不再作为安全达标证明，新策略待验收 |

## 5. 匹配器实验史：七个方案为何全败（2026-09-12）

同一数据集（同人左右食指、位置多样模板库、多帧 probe）上，所有经典
匹配方案无法区分真假：

| 匹配器 | 真手指 best 分数 | 冒充 best 分数 | 结论 |
|---|---|---|---|
| NCC（±30 窗，多帧最佳） | 0.36–0.96 | 0.38–0.80 | 重叠，冒充可高至 0.80 |
| 掩码 NCC（非零并集） | 0.36–0.67 | 0.38–0.70 | 与普通 NCC 无差异 |
| Bozorth3（2x，4–10 细点） | ~0 | 0–7 | 细点太少，共识匹配失败 |
| Bozorth3（4x，54 细点） | 0 | 0–7 | 细点为增强伪影，帧间不可重复 |
| POC / BLPOC | 0.05–0.29 | 0.04–0.34 | 完全重叠 |
| 方向场（结构张量块方向） | 0.023–0.026 | 0.019–0.026 | 完全重叠 |
| SigFM（SIFT+Lowe+几何投票） | — | — | 跨按压 Lowe 通过仅 2–4 对（<5 下限）；自匹配 3.5 亿票证明移植正确 |

**根因（原始帧统计实证）**：按压帧原始灰度 std 仅 3.0（空帧 2.7）——
脊线可见度完全由驱动管线（背景扣除+拉伸）合成，原始信号信噪比极低。
一切依赖"自然纹理可重复性"的描述子（SIFT/细点）都没有原料；一切
全局相关性（NCC/POC）又被同人食指的结构相似性淹没。

注：EH577 作者的 NCC 匹配器大概率存在同样的 FAR 问题（其未发表
同人不同指测试数据）。

## 6. Windows 引擎移植：终局方案

> **2026-12-05 勘误：本节所述 `egis0575-matcher.c` 不是 DLL 引擎算法的移植。**
> 它按 §5 的离线经验重建了「11 取向滤波 + 512 位方向直方图描述子 + 平移簇 +
> 角众数」，只借用了 DLL 的系数表；DLL 的真实管线是二值化 → 归一化 → 脊线
> 平滑 → 导数平面 → 候选点 → 主方向直方图 → 多分辨率**旋转网格均值两两比较**
> 描述子，见 [windows-engine-pipeline.md](windows-engine-pipeline.md)。
> 真机证据：加固后真手指 144 个（探针,模板帧）对中 143 对判零，异指与真手指
> 各项统计量同区间；DLL 原版在同一机器工作正常。已按 DLL 重做逐函数移植，
> 提取链路逐字节对拍通过（同文档）。

**“终局方案”为历史标题，不代表安全定案。** 已有本地 `0.2.2-1.1` 实际
异指 `verify-match` 报告，根因尚未定案。实际 C matcher 的**合成特征**复现
证明：多个 probe 点可复用一个 gallery 特征，second chance 关闭时也能得
**390 > 335**。这不是完整 NBIS 提取+USB 采集误接受证明，不能据此宣称已找到
全部实际根因，或认定仅关闭 second chance 即可安全。

时间线（历史）：反编译架构还原（2026-09-13 从 Animeshz Ghidra 档案）→ 系数表
提取（EgisTouchFPEngine0575.dll，签名扫描定位，见
windows-engine-tables.md）→ Python 复刻迭代（离线数据集完美分离）→
C 移植入驱动（`libfprint/libfprint/drivers/egis0575/egis0575-matcher.c`，纯 C 无 GLib，独立可测）。

### legacy/v3 系数方案与本地加固（不是 v5 DLL 管线）
1. 平场归一化 → **11 取向脊线匹配 FIR 滤波器组**（抽头提取自 DLL）
   → 增强图 + 取向图
2. 滤波响应严格局部极大值兴趣点 + 密度 NMS（跨按压几何重复性 52%）
3. 512bit 顶档描述子：4×4 区域 × 32 方向 bin，DLL 金字塔权重，
   主方向 = 获胜滤波取向
4. 本轮在聚类前要求两组均 **11..120** 特征；海明匹配（预算 115/512，
   无 Lowe）仅收**互为唯一最近邻**，probe→gallery 与 gallery→probe 的并列
   都拒绝，禁止复用同一 gallery 特征；再做 8px 平移桶与角度投票。这是本地
   保守加固策略，不冒充 DLL 已证实行为，须 matcher 回归与端到端验证
5. 评分 Σ(128−hamming) − 未匹配特征惩罚(h/2)
6. 双帧模板库一致性仍保留；best **335**、agree **150**、录入同点阈值
   **650** 均不降低，但未为新 signed-centered 管线/匹配器重新标定

### 历史验证数字（不适用于新管线/匹配器；证据强度见本节末尾）
- **离线**（Python 复刻，判据 = 单帧最佳 ≥244 且 ≥2 帧模板库一致 ≥150）：
  真A/真C 全过，假A/假C 全拒（含 438 高分假对被 1 帧一致击杀）——
  FRR 0%（6/6），FAR 0%（0/12）
- **C 移植标定**：C 引擎的描述子位与 Python 参考略有差异（平场边界
  处理 + 取向滤波插值路径不同），分数标度不同。**2026-09-13 重标定**
  （取向4 核修正等修复后，23 个 verify-run 共 125 个 probe，按运行取
  最高单帧分）：可信真手指运行最低 349、可信冒充运行最高 288（含存疑
  运行 321）→ **阈值 335（区间中点）**，agree ≥2 帧 × ≥150 不变。
  （修复前旧引擎：真 336–470 / 假 127–280 / 阈值 300，已作废）
- **真机集成验收**（2026-09-13，修复前引擎 + v0 模板）：右食指 ×3 =
  622/404/381 全 MATCH（早退判定 ~2s）；左食指冒充 = 285 正确拒绝。
  当时已注明需对恢复取向字段的 v1 重录重验；本轮 v3 则另需用户决定后手动
  重录及正负验证，目前尚未完成，不能用这组历史结果代替
- **系统级**（fprintd 全链路，修复前引擎 + 旧阈值 300——现行阈值 335，见 §9；待重测）：`probes=1 best_score=1086/300 => MATCH`

**证据强度**：以上为小样本单机验证——6 个同人按压组 / 12 个异人比较、
阈值在同一批数据上调出、单台 EH575 机型；未做独立留出集、多机型与
FAR@FRR/EER 曲线。数字应理解为"小样本验证通过"，不是统计意义上的
FRR/FAR 声明。扩样本评估（含可去标识化测试向量与评测脚本）见 §9。

### legacy/v3 与 Windows 原版的差异
以下 `335/150` 仅适用于 legacy/v3 matcher；v5 使用固定 `votes >= 5 && score >= 660`，不等于 Windows 自适应会话策略。Windows 原版阈值为 660（自适应 −80/+60 封顶 1.5x）；legacy/v3 因 C 移植
分数标度不同改用固定 335 + 双帧一致（2 帧 × ≥150）。2026-10-04 对自适应
阈值“不移植”的决策来自旧标定（防锤击滞回不是放宽、旧真手指余量 14 分，
见 [windows-agc-threshold.md](windows-agc-threshold.md) §3.3），不是新标定结论。

**本轮策略（已实现，合成回归通过，真机待验收）**：低票二次机会与内存回馈
均默认 **OFF**；只有各自精确 `EGIS0575_SECOND_CHANCE=1` /
`EGIS0575_VERIFY_FEEDBACK=1` 才开启，不降阈值。二次机会是 best 过线、agree
不足时的加倍容差重匹配。旧 36 运行救回 1 真/零冒充翻转仅为旧管线历史结果，
不证明新策略或安装版安全。

回授必须由**同一个 probe** 对**原始 `n_enrolled` 帧**通过严格匹配（含原始帧
agree），并满足自身 best **≥365（335+30）**；不能借另一 probe 的 action 成功，
也不能靠曾回授帧互相证明。回授去重增加与顺序无关的完全重复帧检查，避免
描述子高度重复把自匹配压到 650 以下绕过同点门；验证日志只报告实际通过/
被选中 probe 的分数。原始录入帧始终锚定；16 帧上限（12 原始+4 回授）、
同点去重及 FIFO 仅淘汰回授帧的内存设计保留，但其 FAR 影响尚未验证。旧 47/77
分“余量”不适用于新管线/匹配器，不建议为未验收回授配置常驻 fprintd。

**模板边界**：v3 保留 `(yaa(qqyay)ay)` tuple，以版本 **3** 标记 signed-centered
管线与新 matcher 策略，固定默认几何并保留校准 fallback。加载时拒绝每帧
特征数越界、与顺序无关的重复帧、重复坐标、非法取向或越界坐标。非默认
`EGIS0575_ACTIVE_WIDTH` 仅供采集，enroll/verify 返回 `NOT_SUPPORTED`（待验收）。
未标记预处理的 v1/v2 均不兼容，
用 `DATA_INVALID` 拒绝；绝不自动删除/迁移或读取用户原始数据。离线评测工具
同样只读 v3，并拒绝旧格式、越界特征与重复帧；Python 复刻的对应策略由
`--self-test` 纯合成回归锁定，CLI 默认复现驱动的 6-probe 上限/首次成功即停
（`--all-probes` 可显式全量评估）。由用户决定后手动删除旧录入并重录，仍需
新正负测试，不能把重录当成安全证明。

**0.2.5 engine 模板边界**：新 v6 `(yyaay)` 保存 `raw`/默认 `centered` 输入 tag
及 finalized merged feature groups，组内仍是 feature records。历史 v5 按 raw 读取，
legacy/v3 按自身策略验证；**降回 `0.2.3` 可能不能读取新 v6**，升级不要求迁移、
删除或重录已有可读模板。合法已存 v5/v6 gallery group 的解析下限为 5；实时
engine 候选/probe 仍须至少 11，验证同一 pair 的 660 分/5 票门不变。
每个 probe/gallery pair 只匹配一次，早退、最终判定和日志共用结果；这些改动
有合成覆盖，不把当前 0.2.4-2 有限体验写成 0.2.5 真机验收。

## 7. 稳定性工程（历史真机观测，新修复待验收）

1. 校准链路（读校准→复位→上传→POST_CAL 轮询）稳定出图
2. claim 配额回收 + 校准重传：从 6 帧/claim 放宽到 200（每 130ms 一次
   重传的重压 3.5 分钟内 1865 次导致固件挂死——200 是安全上限内的
   工作点）
3. 采集结束关闭序列（topni1 POST_REPEAT，含 AGC/曝光 `71` 族）：
   防止传感器滞留连续采集模式导致按压失灵（两次复现）
4. 历史幻影在检恢复用了 std<10 背景刷新门与 4 秒 stuck-presence 看门狗。
   本轮将同一背景门用于 warmup/恢复，拒收结构化帧并等抬手/空闲基线，待验收
5. 优雅关闭（延迟到采集循环收尾再释放接口）+ SIGINT 化测试脚本
6. USBDEVFS_RESET 软复位（scripts/reset-sensor.sh）从端点残留/挂死恢复
7. 帧读取挂死时 2s 超时不触发、SIGINT 链失效 → 只能 kill -9 + 复位，
   根因与固件疲劳相关，关闭序列（第 3 条）为主要缓解
8. 长会话渐进失敏（>10 分钟轮询 coverage 50%→2–5%）→ **驱动内看门狗已随
   v0.2.0 实现**：10 分钟预防性完整重初始化 + weak-press 失敏检测（8 秒
   窗口 ≥8 帧，2026-09-16 从 20 下调：间歇重按的轻度失敏也要能触发）
   → 回收 claim + 重跑校准链自动恢复；见 §7 第 7 条的硬挂死
   场景仍用 USBDEVFS_RESET 手动恢复
9. **USB runtime autosuspend 固件假死（2026-10-11 生产事故，枚举级）**：
   闲置 ~1.5h 后唤醒失败 → libusb open 即 EIO、disconnect、枚举 -110 风暴、
   power cycle/热重启无效，唯彻底冷启动恢复。根因在固件挂起/唤醒路径
   （推断）；修法全部在电源管理层（驱动协议层无从介入，故障发生在
   libusb open 之前）：v0.2.3-3 起本包 hwdb 移除 0575 的 ID_AUTOSUSPEND
   （`fprint-list-udev-hwdb.c` denylist），主机侧三层兜底（hwdb 覆盖 /
   udev 规则 / TLP denylist）。清单见 protocol §8 第 7 条

## 8. 已发现的上游问题

- （已核实撤销）topni1 `egis0575.c` 曾记录为存在 `FPI_DEVICE_Egis0575`
  笔误（应为全大写 `FPI_DEVICE_EGIS0575`）。2026-09-13 复核：对该 fork
  全部历史提交 grep 无此字符串，当前代码为正确写法——该记录有误，
  无需回报。

## 9. 遗留问题

1. 尚无 0.2.5-1 或当前开发分支系统安装后的独立硬件与带身份标签的 FAR/FRR 安全验收
   （历史本机检查记录见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)）。
   升级不要求重录已有可读模板；后续扩样本检查须另获用户授权。不能宣称误接受根因全解，
   identify（1:N）的安全性与模板库上限仍未测。
2. **历史标定待替代**：旧 47 分余量（288 vs 335）及存疑运行
   verify-run-154913-1(299)、194308-4(307)、195936-2(321)、195936-4(316)、
   20260916-112953-2(311) 保留供追溯，标签待补。2026-09-26 的 36 运行/
   4 会话回馈回放低分峰值 321→321，只描述旧语料，不再称“回馈 FAR 中性”，
   不能用于新管线/匹配器；见 [verify-feedback-eval.txt](verify-feedback-eval.txt)。
   335/150/650 尚未重新标定，需独立扩样本评估。
3. 帧读取硬挂死（2s 超时都不触发、SIGINT 链失效，§7 第 7 条）时的自动
   USBDEVFS_RESET——失敏看门狗已在驱动内实现（§7 第 8 条）；校准块损坏
   （含 2026-09-14/15 实测的全零块形态：固件后台秒~分钟级重建）已由
   恢复路径覆盖（首次立即重读 → 第 2 次优先 template-embedded、否则
   previous-session 副本 → 1Hz 有上限重读，恢复上限仍为 7 次；adopted 块
   首次 warmup 全 0/全 FF 则清 current+last 缓存并退回重读。已有合成用例覆盖
   短/零读取、副本选择、采用失败与取消/dispose，真机恢复仍待独立验收，见 protocol §8 第 3 条）；帧读取硬挂死此极端场景
   仍需手动 scripts/reset-sensor.sh
4. 长时匹配阈值自适应（Windows 有）——2026-10-04 的不移植结论基于旧
   标定：防锤击滞回（有效阈值 ∈ [735,990]，不低于 base）与放宽 FRR 相反，
   旧真手指余量仅 14 分（349 vs 335）；详见 windows-agc-threshold §3.3。
   这不是新标定；本轮不降阈值，低票二次机会默认关且待验收（§6）
5. 上游化补丁整理（含 matcher 独立文件 + 协议文档），目标
   [libfprint 上游](https://gitlab.freedesktop.org/libfprint/libfprint)
