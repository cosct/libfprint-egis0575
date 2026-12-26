# Windows 引擎与前处理逐函数移植和离线对拍（型号 5）

> Linux 已发布版本：**`0.2.5-1`（tag `egis0575-v0.2.5`）**；尚未完成系统安装后的独立硬件/安全 FAR/FRR 验收。
> 此前独立 `build-check` 的历史本机记录保留在 §8；3.7.2.1 后续查证及未发布本地适配基础见 §9–§11。
>
> 状态：**特征提取链路、v5 普通 matcher 与图像重算 rescue 已有合成 DLL 对拍覆盖**；
> 驱动只在显式 `EGIS0575_ENGINE_RESCUE=1` 时为 v5 验证保留 probe 图像并启用
> rescue，默认仍关闭。原生图像质量分类器也已移植为显式 `shadow`/`native` 试验开关，
> 未完成真机 FAR/FRR 或 Windows 会话验收。0.2.5 的输入改动基于此前已记录的
> Issue #1 两台 SF314-43 反馈，将 v5 新录入默认输入从 sensor raw 改为 warm-background signed-centering
> 的 103×52 帧；这与当前 Linux Stage-2 输入一致，但 Windows 调用方是否在
> `AcceptSampleData` 前使用完全相同的变换仍是未知。本文件区分可重复的仓库回归、
> DLL 合成对拍和真实设备证据，不把局部移植写成完整 parity；英文版待补。
>
> 背景：2026-12-05 真机诊断证明，此前随 v0.2.1 发布的 `egis0575-matcher.c`
> **不是** Windows 引擎的算法移植（只借用了 DLL 的系数表，算法结构是在离线数据集
> 上试出来的）。真机上真手指 144 对候选对里 143 对判零，异指与真手指的统计量
> 完全同区间。原始 DLL 在同一台机器上工作正常，因此按 DLL 重做逐函数移植。

## 1. 方法与工具

- 反编译：Ghidra 12 headless，对 `acerdrv/.../x64\EgisTouchFPEngine0575.dll`
  （324232 字节，v3.7.1.1）做全量导出，635 个函数。
- **对拍（关键）**：用 Unicorn 直接加载该 DLL 并调用内部函数（自带 msvcrt 以
  桩函数接管），以纯合成图像为输入，逐阶段比较移植输出与 DLL 输出。
  没有对拍就没有移植：反编译在卷积 SIMD 路径、局部变量别名等处多次误导。
- 合成图像：LCG 噪声、同心环+栅格、纯色（退化）。全部由确定性种子生成，
  不含任何传感器帧或用户模板。

## 2. 型号 5 配置（`FUN_1800130c0`，经 `FUN_180004200` 选择）

EH575 是型号 5（宽 103 × 高 52）。生效参数：

| 索引 | 值 | 含义 |
|---|---|---|
| cfg[3] | 3 | 描述子通道数（图像 / 旋转后 gx / 旋转后 gy） |
| cfg[4] | 9 | 描述子半径（tier 网格覆盖 ±9 像素） |
| cfg[5] | 1792 | 重采样比例（×1024，即 1.75×） |
| cfg[6] | 1 | 二值化模式（`FUN_1800120b0`） |
| cfg[7] | 2 | 归一化模式（`FUN_180011bc0`） |
| cfg[0] | 16 | 脊线核选择（16-10=6 → 9 抽头核） |
| cfg[0x15] | 660 | 验证基础匹配阈值（Windows 侧另有 `cfg[0x21]=735` 起始的自适应滞回，见 windows-agc-threshold §3） |
| cfg[0x16] | 5 | 最少配对细点数 |
| cfg[0x0a] | 1 | 多候选角度标志 |

以下既有对拍采用的 Linux／oracle 输入路线：原始帧 103×52 先面积重采样到
176×88，再按 1.75× 双线性放大到 308×154 后提取。**不是**旧驱动的 2×/206×104，
也不能据此推断完整 WinBio 入口采取同一路线。后续 3.7.2.1 内部入口的直接
103×52 → 180×91 证据与离线适配见 §9；既有模板仍保留308×154语义。

## 3. 提取链路（已移植，逐字节一致）

| 阶段 | DLL | 移植 | 说明 |
|---|---|---|---|
| 面积重采样 | `0x4540` | `egis0575_e_area_resample` | Q10 可分离盒式重采样，输出覆盖输入缓冲 |
| 双线性重采样 | `0x11900` | `egis0575_e_bilinear_resample` | 像素中心对齐，Q10 |
| 二值化 | `0x120b0` | `egis0575_e_binarize` | 12×12 块结构张量分类 → 最高类均值 ×½ + 127 对齐阈值，作用于半径 12 盒式模糊图 |
| 块分类 | `0x11e50` | `egis0575_e_block_class` | 方向性/各向异性三分类，带均值平方差门 |
| 均值平方差 | `0x11c60` | `egis0575_e_image_mean_square_deviation` | |
| 盒式模糊 | `0x7780` | `egis0575_e_box_blur` | 滑动列和 + 行内滑动，边界只除有效像素 |
| 局部对比归一化 | `0x7a30` + `0x11bc0` | `egis0575_e_normalize` | 半径 8 窗内 |模糊−二值| 均值为半宽，重映射二值图；最后替换模糊图 |
| 平面化 | `0x13690` | `egis0575_e_plane_from_image` | 字节 → Q13 |
| 脊线平滑 | `0x14250/0x142d0` | `egis0575_e_plane_convolve` | 9 抽头核 `{361,1415,3757,6748,8205,6749,3757,1415,361}`，行/列各一，边界钳位 |
| 导数平面 | `0xfc20/0xfa80` | `gradient` | 步长 2、权重 3/10；二阶导 + 二阶交叉；响应 = (sy·sx − c²) 舍入 |
| 候选点 | `0x14d60` | `detect_candidates` | 严格 3×3 极大且 > cfg[1]=1000，非 0xff 像素，半径 √7 抑制，容量 (w·h)/81 截断 |
| 亚像素 | `0x150b0/0x151f0` | `subpixel_offset` / `egis0575_e_refine` | 二次曲面拟合，行列式门槛，失败丢弃 |
| 主方向 | `0x15430` | `orientation` | 11×11 步长 2、金字塔权重、45 个 8° 直方图箱 + 8 箱前景环绕，8 箱窗滑动 46 次取模最大 |
| 描述子 | `0x15770/0x15b70` | `sample_cells` / `descriptor` | 2×2/3×3/4×4 三档旋转网格（格 9/7/5 像素），格均值两两比较成位，每通道 162 位 |
| 序列化 | `0xeb20/0xebb0` | `egis0575_e_serialize` | 11 字节头 + 每特征 69 字节（8 字节头 + 61 字节描述子） |

**外部对拍记录**：已有 4 个合成帧（噪声 584 特征、两帧结构化 435/585、一帧结构化 128 特征）的逐阶段逐字节比较记录，包括描述子与序列化载荷 SHA-256。

**仓库回归**：当前 `libfprint/tests/test-egis0575-engine.c` 固化了两个可重复 raw vector 的最终 payload SHA-256（噪声 584 特征、结构化图案 359 特征）、提取确定性和 matcher 边界。oracle 的 `--extract` 比较这两个普通提取用例；`--extract-live` 另对两个显式设置 DLL `cfg[2]=1`、保留 probe 图像的提取用例比较 payload 与保留图像摘要，`--quality-source` 覆盖 33 个合成质量用例（含预期拒绝）。仓库测试没有固化上述外部记录中的全部中间平面或四个完整 reference frame，因此两者不应混为同一覆盖声明。

## 4. 有意偏差

1. **外层封装不加密**。DLL 的 `FUN_180004ec0` 在 `0x44/长度/0x45` 外层里用内置
   密钥做混淆（`FUN_180009900`）。我们的模板存于 fprintd 本地存储，不需要该
   混淆，移植只保留同形的长度外层。因此**模板格式与 Windows 注册表 blob 不通用**。
2. **恒定图像退化**。对完全恒定的输入，DLL 会给出与堆残留相关的候选（实测某帧
   585 个），移植给 0 个。传感器异常时可能返回恒定或饱和帧；Linux 保留拒绝路径，
   不复现依赖堆残留的结果。
3. 外部 DLL 对拍工具对未覆盖导入采用 fatal trap，不把未知导入伪装成零返回；当前
   合成 fixture 未触及这些导入。Linux 移植本身不调用 Windows 导入。

## 5. 匹配链路状态

匹配入口为 `FUN_18000bad0`（遍历模板帧）→ `FUN_18000ab80`（单对匹配，含
描述子汉明、次优歧义处理和普通分支的状态配对）。基础阈值 cfg[0x15]=660、最少
配对 cfg[0x16]=5。移植侧的 `egis0575_e_match_full()` 已覆盖普通分支的
gallery 顺序配对、碰撞替换、角度/位置模式、未匹配扣分，以及 `FUN_18000a6c0`
对应的图像重采样、重算描述子和旋转 rescue。`tools/egis0575-engine-oracle.py`
对 52 个确定性 matcher 夹具（含 `noimage-invalid-sentinel-rotation` 和 4 个 rescue
夹具）逐项比较 score/votes/rotation/translation/rescued count；这些结果是 DLL
合成对拍，不是真机 FAR/FRR 证明。本轮另有受限的本机验证，见 §8；它不证明
救援分支已触发或优于关闭配置。

驱动的 v5 验证按已存模板策略准备 **103×52 engine 输入**：v6 遵循其
`raw`/`centered` tag，历史 v5 按 raw；只有新录入默认 centered。它不把 NBIS 的
208×104 stretch 输出再喂给 engine。设置 `EGIS0575_ENGINE_RESCUE=1` 才调用
`egis0575_e_extract_live()` 并把
单次实时 probe 图像上下文传给 matcher。
该上下文从不序列化，不需要 gallery 图像，与现有 v5 payload 兼容。rescue 不会降低
`votes >= 5 && score >= 660`，不会改变录入模板格式，也不会替代真机验收。

v5 验证在任一有效 probe 对任一 gallery 帧同时达到 5/660 时立即成功收尾，否则
最多收集 6 个 probe。已开始的按压回合在抬指或帧回调触发 1400ms 回合超时时收尾：
有有效 probe 但无通过 pair（包括零票/低票）为 `NO_MATCH`，没有有效 probe 才为
`RETRY`；尚未接触的 idle verify 继续等待。1400ms 不是整个 action 的总期限。

0.2.5 每个 probe/gallery pair 只匹配一次，早退、最终判定和日志共用结果。合法已存
v5/v6 gallery group 的解析下限为 **5** 条 feature records；实时 engine 候选/probe
质量下限仍为 **11**，同一 pair 的 **660/5** 门不变，其他 payload 边界校验保留。
已包含的 adaptive settle 仅用于 v5 verify、默认关闭，固定非空
`EGIS0575_FINGER_SETTLE_MS` 优先；录入选帧是独立的默认关闭实验，只影响后续
新录入，不修改已有模板。这些有合成覆盖，但不是 0.2.5 真机收益或安全验收。

## 6. 证据索引

- 反编译导出（/tmp，可再生）：`engine_decomp.c`（635 函数）。
- 配置表：型号分支 `FUN_1800130c0` 用例 5；几何 `FUN_180004200` 用例 5。
- 系数表：sin/cos Q16 `0x3eac0/0x3f060`；atan2 LUT `0x40320`（129 项，8°/项），
  金字塔 `0x40130`，脊线核 `0x3ffd0`。
- 逐字节对拍：`libfprint/tests/test-egis0575-engine.c` 两个合成帧的 SHA-256。

## 7. 匹配与模板链（2026-12-05 历史真机帧离线重放，非当前会话验收）

**历史单机离线样本结论：原版引擎配合移植提取链路可区分该批所测两指；这不是当前 FAR/FRR 或 Windows 会话验收。** 用 414 帧真机
采集（右食指 6 次、左食指 6 次按压，另一次单测）离线重放，直接调用原版
`FUN_18000bad0 → FUN_18000ab80`：

| 配对（按压中段帧） | 原版 DLL b7b0 | 历史移植记录（含合成参考，非当前 matcher 输出） |
|---|---:|---:|
| 同一帧自匹配 | 56320 | 768（合成边界夹具） |
| 同按压相邻帧（0043 vs 0044） | 12928（历史 fresh-instance 对拍） | 16587 |
| 同指跨按压（0043 vs 0074） | **788（历史 fresh-instance 对拍）** | **773 / 10 votes** |
| 异指（0043 vs 0398，左食指） | **0** | **0** |

上表保留历史离线测量与合成边界参考，不能作为当前 matcher 的回归期望或把分数与 DLL 等同。
0.2.5 新模板是 version-6 `(yyaay)`，保存 pool/finalize 输出的 merged feature groups；
**每个合并 group 内仍是 feature records**，不是序列化的 probe 图像，也不是 Windows
注册表 blob。历史 version-5 模板的逐帧 payload 仍可读取。
rescue 仅在验证期显式保留实时 probe 图像上下文时可用；已有合成 DLL 对拍，但没有
真机 FAR/FRR 或 Windows 会话验收。

要点与勘误：

- 早前用「平移聚类 + 汉明计数」的近似统计得出「真/异指无区分度」，该结论
  **作废**：那是近似器与 `ab80` 配对策略不同造成的，不是数据本身不可重复。
- 取帧必须取按压**中段**；动作开头几帧是手指尚未落下的空闲帧，互比恒为 0。
- 记录布局与 `ab80` 完全一致：`+0x00` x(i32)、`+0x04` y(i32)、`+0x08` 响应、
  `+0x0c` 曲率标志、`+0x0e` 角度(i16，负值无效)、`+0x10` 61 字节描述子。
- 匹配门：汉明预算 cfg[0x12]=115；歧义比 cfg[0x10]=700/1024；普通分支按
  gallery 顺序取描述子最近/次近邻并做唯一 probe 配对；空间距离 9 和
  `|dx|,|dy| < 10` 的候选只属于救援阶段，角度负值跳过；几何校验在
  `FUN_18000a6c0`。

模板链（`EngineAdapterCreateEnrollment` `0x1c670` → `UpdateEnrollment`
`0x1cd10` → `Merge` `0x6ed0`/`0x63e0`/`0xf0f0`）：

- 目标帧数：型号 5 默认 **10**；注册表 `Minimum Fingerprint Samples`（8..20）
  覆盖后按模式 −1/−2。
- 逐帧评估 `FUN_180005b10` 返回 1=IMAGE_OK（入池）、3=HIGHLY_SIMILARITY
  （pinned DLL 实跑显示仍入池，池计数继续增加）、4=REDUNDANT_ACCEPT、2=触发合并。
  这一区分来自十帧 deterministic pool 夹具；完整 WinBio 的 REDUNDANT 参数和总尝试
  状态仍需更多证据。
- 合并 `FUN_18000f0f0`：对池内每帧，若有效记录数 ≥ cfg[0x16]=5，则用
  `FUN_18000ec70` 把该帧记录**原样拼接**进合并块（头 0x145），不是坐标融合；
  外层再经 `FUN_180004ec0` 加 0x44/长度/0x45 封装与混淆（真机 trace 169959 字节）。
  当前 C port 的 directed graph、priority、merge 和 170000-byte budget 已接入
  finalize API，并用 pinned DLL 的 identical/separated synthetic fixtures 对拍：
  12-feature merged group 的 feature payload 为 839 bytes，SHA-256
  `7b43be59c1d9ba2634263bc0c5ab0ddda5e0a0203004af1657579d72a275dfb3`。

当前驱动 v5 默认使用 model-5 的 10 个样本（`EGIS0575_ENGINE_SAMPLES` 可覆盖
8..20），相似但提取/序列化成功的候选继续入池；日志还记录 post-Stage-2 `attempts`
和当前 `pooled` 数量，但这两个字段是 Linux 诊断，不是 Windows `MAX_ENROLL_TRY` 或
`CurrentEnrollNum` 的定案映射；达到目标后输出 version-6 `(yyaay)`
模板中的一个或多个 merged feature groups。same-placement helper 仍保留
`score >= 240`、`votes >= 2`、严格平移/旋转边界，用于诊断和候选路径保护，不再把
相似返回码当作拒绝。验证的 feature-record matcher 已按 `ab80` 普通分支接入，单个
probe 达到既定 5/660 门时成功早退；`a6c0` rescue 已在纯合成输入上对拍但默认关闭。
这证明的是明确夹具上的 pool/finalize 路径，不是完整 Windows WinBio enrollment parity
或安全验收；AE/feedback 持久化也仍未移植。

0.2.5 新 v6 模板记录 `raw`/默认 `centered` 输入 tag；兼容读取历史 v5（raw），
legacy/v3 也继续按自身格式验证。**降回 `0.2.3` 可能不能读取新 v6 模板**。
升级不要求迁移、删除或重录已有可读模板，不在 engine 与 legacy 之间自动回退；
这不是 Windows 注册表 blob 的格式兼容性，也不是安全验收。

## 8. Local hardware checks

### 当前系统安装的 0.2.4-2（本机有限体验检查）

用户当前已安装 **`0.2.4-2`**，明确反馈体验不错；已有成功与未命中日志，但没有
逐次按压的身份标签，不能据此把每次 MATCH/NO-MATCH 归为真接受/误拒/误受，
也不能计算 FAR/FRR 或宣称安全验收。**本次 `0.2.5-1` 尚无系统安装后的独立
硬件/安全验收**；下述独立构建记录不是 0.2.5 真机结果，也不覆盖两项默认关闭的新实验。

### 此前独立 build-check（历史记录）

此前检查只在 **Acer Swift SFX14-41G / EH575** 上运行本地 `build-check` 的独立
`enroll` / `verify` 示例，显式使用 `EGIS0575_ENGINE=1` 新录入 v5 测试模板。
这些历史构建默认仍为 legacy/v3 录入；当时 `0.2.3` 变更改为新录入默认 v5，
验证按模板格式分派。以下历史结果不覆盖 legacy/v3，也不等于 issue #1 的
SF314-43 或 PR #3 的 SF314-59 已通过验收。当时系统 fprintd 使用未改动的
`0.2.2-10` 包、`0.2.3` 尚未系统安装；该主机快照不代表当前状态或读者的安装版本。
当时没有改写现有系统模板或修改 PAM，安全验收未完成。

| 历史独立构建配置 | 历史观察（非 0.2.4-2/0.2.5 结果） | 限制 |
|---|---|---|
| v5、默认 NBIS 质量门，rescue/native/AGC/feedback/second chance 关闭 | 用户确认 6 次同指 MATCH、4 次异指 NO-MATCH；5 次成功只用 1 个 probe，另一次用 2 个 | 小样本功能检查，不是 FAR/FRR、跨设备或完整系统认证验收 |
| quality=shadow，其他实验开关关闭 | 共 5 次 MATCH、6 次 NO-MATCH；5 张成功帧的原生类别为 `5,2,4,4,4`，均非 3；用户另指出一次靠右同指 no-match | 未取得全部按压身份标签，不据此计算识别率；shadow 不改变接纳规则 |
| rescue=1、默认 NBIS 门，native/AGC 等关闭 | 按顺序标注的 8 次：居中同指 2/2 MATCH、靠右同指 2/3 MATCH（1 次误拒）、异指 3/3 NO-MATCH | 未观测救援重算次数，也未执行同序 rescue 关闭对照，不能证明分支触发或收益 |
| 空闲采集时取消 | 两轮均观察到取消后 shutdown、接口释放及进程正常退出 | 仅覆盖这些主动取消，不代表所有传输失败或恢复场景通过 |

rescue 开启一轮的居中成功耗时为 **342/348 ms**；shadow 一轮的 5 次成功为
**340–365 ms**。计时均从驱动报告检测到手指到输出判决，不包含 USB 打开、
校准、用户等待或桌面/PAM 开销，不能写成完整解锁时延或与 Windows 的等条件比较。

### 原生质量门的适用性缺口

shadow 已证明当前 native 的 class-3-only 规则会拒绝上述 5 张已能成功匹配的帧。
这不意味着整次 native action 一定失败（后续帧未测试），也不允许随意放宽类别。
类别不是身份标签；异指图像满足质量门本身不等于误接受。

保留的 Windows `AcceptSampleData`（`FUN_18001c230`）在提取成功之后，仅当
`ProcessIdToSessionId` 成功且进程会话等于 `WTSGetActiveConsoleSessionId()` 时，
才执行“分类不等于 3 → RejectDetail 5”。它不是普遍适用或已证明 PBA-only 的规则。
Linux 当前实验 native 门没有该会话条件。定位锚为本地保留反编译
`EgisTouchFPEngine0575.c:21877–21894`；合成 oracle 只验证分类器内部算术，不覆盖
完整的采集到 `AcceptSampleData` 交接。真实输入、预处理和调用策略的对应关系仍需
核对，尚不能把分类分歧归因于会话条件、像素极性或移植错误中的任何一项。

**当前决策：继续保留默认质量路由，rescue、native/shadow、AGC、feedback、second
chance、adaptive settle 与录入选帧均默认关闭。** 上述历史检查未测试 native 替换
或 AGC，用户暂不继续开关实验；0.2.4-2 的有限体验也不证明两项新实验的收益。
原始帧、模板、完整日志及 DLL 不随提交发布；这些观察不撤销历史误接受警告，
也不构成安全验收、活体能力或 Windows parity 声明。

## 9. 后续 3.7.2.1 研究与本地适配基础（未发布）

微软目录中两份明确支持0575的3.7.2.1 CAB及三模块FileVersion已核对，INF
`DriverVer=07/01/2021,3.7.2.1`。两包PE sections一致，下载目录年份不是算法日期。
Engine候选SHA256为 `f72bad5b6734bbe2c27bb1d74c3f02a0a69798a3ecd81744f2236400edda7957`。
对已选内部路径的31项old/new/Linux差分一致，未据此宣布完整Windows算法等价。

新内部提取入口RVA `0x16d70` 用传入宽高与1792缩放：直接103×52得到180×91；
原6850包装也不强制176×88。两组直接输入的旧／新DLLpayload一致：noise202条、
13949字节、SHA `586b6c9588cc7e46d50e9a368d3d88657a8dcd6b4b118d44f477999801cbe8f6`；
structured183条、12638字节、SHA `75c12d6b545601dd49fb7402fa481053682824dbb2ee84636be6de9277d5566d`。
WinBio六参数完整入口仍被真实Windows imports的fatal trap阻断，没有伪造成功桩。
这些是内部几何证据，不是实际Windows采集或完整入口对拍。

本地engine新增独立geometry API复用提取／匹配／merge核心，旧extract/finalize
仍严格308×154，新离线入口严格180×91，`engine_match` 与 finalize 均拒绝混合尺寸。上述两组golden及
8/10/20样本回归已通过；反相／垂直翻转仅是独立图像步骤，没有拼接成完整Windows
预处理。新structured向量发现的tensor平方溢出现已显式保留32位回绕，原golden不变。

协议适配仅校验有证据的ACK命令；VDM-only来源、上传generation与从 `CAL_PHASE_3[0]`
（`62 67 03`）`resp[9]` 采集的 `fill_mean`（`calib[0x14FA]`）明确分离，没有
实现完整Windows 12标量／坏点cache、默认AGC、71参数、硬件detect或PM恢复。
这些变更仅在本地开发分支，尚未合并发布、系统安装或真实USB验收，现有模板和运行时
raw/centered、NBIS/live11及660/5门保持。详见[本地适配边界](optimization-plan.md#本地适配基础开发分支未发布)。

## 10. 3.7.2.1 UMDF 校准与离线前处理（未发布）

本节不是上面的 Engine DLL：目标为同一官方 3.7.2.1 包中的
`EgisTouchFP0575.dll`，SHA-256
`1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b`。
重新隔离下载的 CAB 为 369588 字节，SHA-256
`8ddb9a58a2f45d50ca6c2144c742710a732d5a3768b12c2c1d972fa7a26422df`。
所有 RVA 均相对该 DLL 的 `0x180000000` image base。下文明确区分 ASM 静态证据、
受限机器码模拟与 Linux 离线实现；没有运行 DLL 初始化、TLS、服务或真实 USB。

### 10.1 校准 host 字段与缓存：不能转写为 USB 布局

相对 `calib = *(TLS value)` 的十二个标量字段都是 **u8**，而不是十二个 DWORD。
缓存写回调将 byte 零扩展为缓存整数，读回调只取低八位。这种本地缓存表示不改变
host 字段宽度，也不是线上包格式。

| Host offset | 独立缓存键 | 已确认生成来源（静态） |
|---|---|---|
| `0x01` | `sensor_gain` | `8C98` 读取全局 `3B7B0`，目标 PE 初值 `05` |
| `0x02` | `sensor_vref_sel` | `8C98` 默认分支写 `0F` |
| `0x03` | `sensor_dc_p` | 同分支 `WORD(+2)=080F` 的高 byte `08` |
| `0x04` | `sensor_dc_c` | 同分支写 `20`；另一分支依赖硬件搜索 |
| `0x05` | `detect_gain` | `81F4` 写 `0A` |
| `0x06` | `detect_vref_sel` | `81F4 → B980(0D,3,calib+6)` 硬件读取 |
| `0x07` | `detect_dc_p` | 同上 |
| `0x08` | `detect_dc_c` | 同上，随后按测量值递减 |
| `0x09` | `detect_dc_f_g` | AE44 fresh 默认0；B200可cache覆盖；**非零校准生成来源仍缺** |
| `0x0A` | `detect_mean` | AE44 fresh 默认0；B200可cache覆盖；**非零校准生成来源仍缺** |
| `0x0B` | `detect_thh` | 局部测量值加全局 `3B7AC`，目标 PE 初值 `50h`，u8 回绕 |
| `0x0C` | `detect_thl` | 写 `00`；`+0x0D` 是另一个状态 byte |

默认 sensor 分支不能泛化到硬件搜索分支。`81F4` 日志中的 `detect_mean` 是局部
采样值，不是已经写入 `+0x0A` 的证明；不能从 VDM 猜测这两个字段的非零测量值。
ASM 锚点：`8CAE/8CBC` gain，`8D07–8D0F` 默认字段，`82AD–82E0` detect
读取与调整，`8311–8323` thh，`838F` 的 `WORD(+12)=FF00`。

后续静态检查已闭合**fresh-object 初始化**：`1553C@15561 → AE44`；AE44在
`AE7C–AE96`调用`LocalAlloc(40h,29F4h)`，`40h=LMEM_ZEROINIT/LPTR`，成功分配
清零整个calib块，包含`+9/+A`。随后`AEC6/AECB/AED5`只宽写`+0/+29EC/+29F0`，
不覆盖二者。`AE68`的memset仅清object+8的TLS／指针状态，不冒充直接清calib。
factory保存object+70，B554/B200上层减70回同一对象的链已核对。

这不是“每次重新校准都变成0”：B200在`B334/B345`、`B353/B364`分别读入`+9/+A`，
`17860@178A1/178A5`只写缓存整数低byte；**后续缓存读取失败不回滚先前字段**。
B554在`B6A2/B6C1`只导出当前值。限定检查constructor、`76EC → 8C98/9B68`及
`81F4`后，未发现二者的另一个测量writer；非零校准生成来源仍未闭合。fresh0、cache
覆盖与硬件测量必须区分，不能将这些默认值写入当前Linux VDM-only运行时状态。

两个 blob 是**分别命名、分别回调**的缓存项：

| 缓存键 | Host offset | 长度 | 生成来源 |
|---|---|---|---|
| `vdm_bk` | `0x000E` | 5356 | `76EC`，`7748–7758` 复制采集缓冲区 |
| `bad_pixel` | `0x14FB` | 5356 | `85D0` 三帧阈值 OR 与线性后继扩展 |

`+0x14FA` 是另一个硬件测量均值 byte；`+0x29E8` 是 host int32 坏点计数。
它们不属于上述两个 blob 缓存键，不得把整段 host 内存当成一个校准 wire blob。

`76EC` 依次调用 `8C98 → 9B68 → 85D0`；`B554` 在 `76EC/81F4` 都返回 0
后依序写十二标量与两 blob，任一缓存回调失败返回 0，全部完成返回 1。`B200`
读同一组键后仍要求 `9324/9B68` 返回 0 才返回 1；读取本身不验证 mask 基础门。
标量回调为 `18F90/17860`，blob 回调为 `18FE0/17C20`。

**基础 mask 门、硬件成功、缓存成功必须分开**：`85D0` 在 `8773` 先写坏点
count，再在 `8775/87E6` 检查中心和数量；最终 `8C7F–8C93` 返回的是
`BA54(26,6,grid)` 的硬件写结果，不等于纯 mask gate。因此不能仅凭 B554 或
85D0 返回值宣称 mask 基础门有效，更不能把当前 Linux VDM-only 状态升级成完整
Windows 校准状态。运行时未新增这些标量、mask cache、磁盘缓存或采样。

### 10.2 已实现的离线基础纯函数

`egis0575-preprocess.c/.h` 不调用 USB、TLS、WinBio、缓存回调或驱动状态机。
输入是调用方明确提供的数学图像、mask 和 VDM mean；不是新的运行时 profile。

| 离线 API／来源 | 精确行为与范围 |
|---|---|
| `build_bad_mask`，85D0 纯步骤 | 固定三帧 103×52，各帧独立 `sum/5356` 向下取整；`abs(mean-p)>32` 三帧 OR；只扩到原始坏点的线性后继一格，不级联，跨行；输出 0/1 |
| mask 基础返回值 | 中心 `2626` 为 1 或最终 count **>2678** 返回 1，否则 0；恰 2678 可过，拒绝仍保留完整 mask/count。这不是 85D0 硬件返回值 |
| `statistics`，7D04 显式输入抽取 | 仅 `mask==1` 是坏点，填 `(u8)(VDMmean+1)`，不参与 min/max/sum；其他编码参与统计；mean 对好点数整数除法 |
| `subtract_minimum`，8F9C | 先上述统计／填充，再对**全部** byte 减原好点 min，包括坏点，按 u8 回绕；不是饱和减法 |
| `add_offset`，5B9C | `p+offset` 先 signed-int32 回绕，再饱和到 0…255 |
| `contrast_gain`，5B4C | `q=i32(gain16*(255-p)+8)/16`，signed division 向零截断，输出 `255-clamp(q,0,255)`；负数不能改用算术右移 |
| `otsu`，57D0 | 排除 `p>=240`；仅非空 bin 更新候选；两次独立 unsigned64 除法、64 位乘加减回绕、严格 unsigned `score>best`；平局保留最早阈值 |
| `gain/contrast`，4C40/4C74 | `T=otsu`，`g=i32((255-target)<<4)/(255-T)`；保留 T=255 返回16的原分支；不是两个灰度组均值增益。4C74 随后调用5B4C；原生 target140 |
| `invert`，ACF4/AD3C | 固定5356 byte；flag0逐byte NOT，非零flag为 `255-min(255,3*p)`；四处原生调用均为0 |

Otsu 候选左组计数／和为 `L,S`，右组为 `R,Q`。每个操作数先从 int32 符号扩展
到 uint64，再计算：`(S*S*R)/L + (Q*Q*L)/R - 2*S*Q`。每次除法独立，不能合并
分式或替换浮点 Otsu。全空直方图、单灰值、全部>=240返回0。

**安全偏差明确保留**：原7D04先填全图，再在`8027`无条件除以好点数，全坏点会
除零且三个输出尚未写入。离线函数返回`EGIS0575_P_ERROR_STATISTICS`，输入和输出
均不修改，不复制这一故障。它严格限定native103×52，未移植NULL硬件分支或小窗
mask坐标映射。`A204` boot路径另取全图min、不排mask，不与正常capture的8F9C
路径混为一条管线。通用pixel函数只接受正尺寸且width*height<=INT_MAX；不复制
厂商尺寸回绕后静默不处理的输入行为。

### 10.3 角区归一的完整静态链路

`7A34 → 5910 → 14E80/138A0(...,160,80,NULL,3) → 9E04 → 5B9C` 已逐条
核对ASM；它不是现有quality.c的六类模型。四个调用者`9E74/A204/A30C/A55C`
在`9F71/A26B/A35B/A60F`检查全局`33920`，非零跳过7A34；HexRays遗漏了这些门。
纯7A34函数本体不包含该source-global gate；A204第四参数实际未使用，不能冒充开关。

1. 5910把103×52以separable Q10 area resample变成160×80，纵step665、横step659；
   每轴从`step/2`开始累加，先纵scratch byte再横输出。与现有engine area resampler
   规则一致，不等于完整前处理输入策略。
2. 138A0先求floor均值。**mean>=245时不改任何byte**；7A34忽略其返回值，因此
   四个score仍为缩放图`[0,9,40,49]`，不能强制置零。
3. mean<245时：`A=box3(input)`，`B=box9(A)`，`D=abs(A-B)`，`M=box129(D)`。
   每次box都是clipped完整二维sum/count后写byte，不得横纵分别量化。
4. 按B值c、M值m取`lo=max(0,c-m)`、`hi=min(255,c+m)`，映射A：hi==lo保留A；
   A<=lo写0；A>=hi写255；其余`255*(A-lo)/(hi-lo)`向下取整。再box3。
5. 13DAC生成10×5 coherence图：`[1,4,1]`梯度、16×16 tile tensor、clipped3×3
   tile pooling和固定`i32(sum+1152)/2304`；继续signed `/36`、算术`>>2`，
   minEnergy50即2500门。tensor／pooling保留32位回绕。
6. 34F40的sqrt表已对0…65024穷举核对，等于nearest integer sqrt；>=65025饱和255。
   native整数界限排除了负q，并非依赖“输入通常平滑”的假设。13C28只改变第一张
   direction图；mode3回写第二张coherence图，纯7A34可观测实现无需复制该无关副作用。
7. 原图四个8×8角按score<60进低组、>120进高组，60…120忽略。低组为空不改图。
   取低／高组mean L/H（无高组H=0）。flag0且L>=H时全图饱和加255-L，返回255-L；
   否则0不改。非零flag在H>0且L>H时0不改，否则饱和减L，返回非负幅度L。

角区静态链路闭合不自动证明机器码或实机一致；新增离线角区模块的实际差分与
分配失败回归见下述验证结果。默认驱动不调用该模块。

### 10.4 坏点修复：低层离线实现与 B848 尾字节

B848固定先复制5356 byte到栈工作区，再成对消耗mask==1的点并可能
修改线性后一byte，然后才调用4CB0；不能外推4CB0的NULL／negative-rounds检查。
尾部1可能访问scratch[N]。4E54的packed-mask门在原生右下边界也会读取mask[N]；
**勘误**：原先称 padding 未初始化，漏算了 `20F04` 的栈探测写。目标版初值来自入口
`R10` 位 32–39，Windows 实际取值未知。单独的 [B848 受控模拟](eh575-calibration-evidence.md)
已对拍 56/56 组。v7 明确指定 Linux padding 为 0。

已移植为独立 API 的细节包括：4CB0以`mask&1`决定修复、成功立即写mask=2，影响
同轮后续像素；统计仅排`mask==1`，方向gradient门却是三个
`(LE32(mask+row+x-1)&0xffffff00)`的uint32回绕和为零。实际检查三行x/x+1/x+2，
不是通常3×3；任意mask编码不能简化成普通布尔邻域。5254插值末列永不作为源，
无效整行不推进weight index、无效列仍推进，顶边有真实权重错位。没有以普通坏点
插值、近似角区模型或硬件成功stub补齐这些行为。

`egis0575-preprocess-repair.c`的API追加在`egis0575-preprocess.h`，离线实现严格限定
103×52、window16；三个低层
API统一要求完整5357-byte mask storage。gradient最后一组可读byte为
`51*103+101+2=5356=N`，额外一字节足够，但必须由调用方提供，不能借用guard或
分配器默认zero-fill。direction返回原生120-bin编码／255无样本，interpolate返回
像素值／-1无源，pixels返回最后轮未修复数量；三者都与C API成功码0分开。
原生0/1/2轮有界实现保留即时像素／mask2更新，未修复数量大于0不冒充全部修复。

方向只局部复用已核对的`238F0`129-byte表及折算，不引入六类质量分类器或engine
整数度数orientation。`50DD–5102`的真实TEST是double-cross符号，HexRays bit30
解释失真；5254的row pointers保持完整64-bit，不采信伪代码DWORD截断。

受限机器码观测已在gradient `(51,26)`、`(51,25)`记录到非零packed words
`80000000/80000000/0`及其相邻排列，经ADD32回绕为0，实际进入`4F6C`接受分支。
只读hook使用known caller base与稳定R11/R12/R15行指针、R14 delta核对地址／ECX；
**R8会被后续像素临时值复用**，不能把首次迭代的imagebase值泛化到所有循环。
该纠正涉及观测hook而非C算法，不修改寄存器或放宽预算。

校准mask的安全host包装只读原5356 byte，显式padding构成工作5357-byte副本，
按B848的pure pair scan再做两轮修复。它不读取寄存器残留，也不是完整
Windows前处理profile。工作副本完整volatile擦除；固定stack frame5408 byte，
无heap allocation，因此本实现没有可触发的allocation-error分支。

新的实际repair DLL／C对拍592/592一致：pixels124、direction52、interpolate416。
逐标量、全部5356-byte image、全部5357-byte mask（含独立显式padding）均比较，
C API成功与DLL算法返回值分开；每个vendor夹具重复执行并核对记录的DLL-only
golden。实际观测最大mask读取索引5356，没有修改预算、寄存器、PE初始化或TLS。
42个参数／alias C负控和20个calibrated C-only组合控制也通过；**该组原始 oracle 不含 B848 入口**。

主线程又独立执行合并门禁：789 DLL夹具、769实际C比较目标通过，differences为空；
旧197/177及默认125/105的原结果SHA精确复现。新结果SHA为
`218f78ee4507f574555bf70be474d4669f2df90cca15df989f8c7cc7d6581dce`，
heap使用21601856/33554432 byte。20个sum／mean仍不计C覆盖，完整profile仍为null。

这些是所选合成输入的验证，不把C数学回归或host组合控制当作vendor／硬件证明。
整帧all-one mask的
1／2轮实际DLL夹具触发默认执行预算中止，明确记为未覆盖并从通过／native计数排除；
C数学回归覆盖相应极端输入，但不能代替它们的DLL执行，也没有为此放宽保护。

正常capture在B078成功后的`16EE4–16F58`、boot在`16703–1677A`执行最终垂直
翻转：`dst[y*103+x]=src[(51-y)*103+x]`，行内顺序不反转。已存在的独立engine
flip helper符合此规则；它没有因此被拼接为默认Windows前处理链。

### 10.5 离线前处理对拍基线与 Oracle 边界

全部离线前处理、角区、修复、AD80、154E8/选帧与 profile 模块现已统一纳入当前
**13/13**（含 10 组 EH575）普通与 ASan/UBSan `unit-tests` 回归（详见 §11.5）。
CI 在两套构建中均显式校验 10 组 EH575 属于 `unit-tests`，并在 sanitizer 阶段另以
`ASAN_OPTIONS=verify_asan_link_order=0:detect_leaks=1:halt_on_error=1` 及
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1` 直接运行全部 10 组，确保显式泄漏检测不被 Meson setup 覆盖。
introspection／umockdev 回放与实机 USB 验收仍独立于上述离线合成门禁。

`tools/egis0575-preprocess-oracle.py`精确pin上述UMDF DLL的SHA和AMD64架构，只执行
显式allowlist的纯入口，Win64 GP/XMM及第五参数之后的stack布局分别处理；不执行
PE入口／TLS。131个imports默认fatal，仅核实的CRT shim可用，未知import、interrupt
及syscall均失败。本轮每调用使用默认20M指令／3秒（CLI可调但上限50M／10秒），
heap固定受限32MiB；合成TEB只初始化
`GS:0x10 StackLimit`以执行真实stack probe，所有其它TEB／TLS访问均fatal，不能当成
实际Windows运行。CRT memmove的真实机器码51向量、三组真实
stack-probe和cookie、unknown-stage/import与全零结果负控均已运行。

基础125组真实DLL机器码夹具（包含repeat）及golden通过，其中六个已移植pixel阶段
105组与**实际编译的C**逐标量、全部像素一致，C API均返回成功0；DLL的void入口
不把RAX伪装成返回码。另20组sum／mean是
DLL对独立控制，**没有native API覆盖**。JSON区分native agreement和未覆盖阶段，
不把partial或`preprocess_agreement=null`写成完整管线通过。mask／statistics只做
ASM纯步骤抽取和离线回归，不用硬件／TLS成功stub假称85D0／7D04直接对拍。

角区另有48组真实7A34与实际C的偏置／全部5356像素一致，C API成功；这些是
`black_flag=0/1/-1/INT32_MIN`的12张合成图，不包括source-global gate。Noise的
flag0偏置133、图SHA`15611813c1dbe69bf75533fc67694d801563bf06ccac5b9ebffba0dc57b7a790`；
非零flag偏置122、SHA`e2b03c9c9798615af3ca7a2b394f653ba43dd28943e4df73709ceaded5995762`，
已作为精确LCG输入的C golden回归，另有独立逐像素clamp参考。

中间阶段另24组实际通过：12组5910的全部12800输出像素与C area_resample一致；
12组真实5910→14E80/138A0的byte0/9/40/49与C corner_scores逐项一致。Noise四score
为`3/31/17/17`；flat245为`245/245/245/245`且model3缓冲不修改。14E80真实返回
可以是0/6/256，仅记为observed；**不与corner_scores的C成功0比较**。

本轮又独立执行合并门禁：197个唯一DLL夹具（含repeat／golden校验）及177个实际C
比较目标全部通过，`differences=[]`。分组为基础125/105、角区48/48、中间24/24；
20个sum／mean控制不计C覆盖。受限heap使用8812032/33554432 byte，未触达未知
imports／PE入口／TLS。结果摘要SHA为
`6ed61507bc2b318e04c24d025363d514a982d2b2354b1ea5c33b5250268f3f62`。
`native_agreement=true`仅表示所选实际C比较；`preprocess_agreement`和
`full_profile_agreement`仍为null，不能据此宣称完整profile。

所有所选纯阶段可从仓库目录复现（DLL须放在独立下载／解包目录，脚本和源码不放在那里）：

```sh
uv run --no-project --isolated \
  --with pefile==2024.8.26 --with unicorn==2.1.4 \
  python -I tools/egis0575-preprocess-oracle.py \
  --dll /absolute/path/to/EgisTouchFP0575.dll \
  --preprocess-source "$PWD/libfprint/libfprint/drivers/egis0575/egis0575-preprocess.c" \
  --corners --corner-stages --self-test --verify-repeat
```

省略`--corners --corner-stages`只跑基础125/105；重复指定
`--stage area_resample --stage corner_scores`只跑中间24项，
`--stage normalize_corners`只跑角区48项。缺少必需参数、未知stage／fixture、
空选择、要求C对拍却没有native比较目标的选择均明确失败，不能当成空跑通过。

### 10.6 修复阶段复现

保留上一节基础／角区基线，加入可选repair组可复现789/769合并门禁：

```sh
uv run --no-project --isolated \
  --with pefile==2024.8.26 --with unicorn==2.1.4 \
  python -I tools/egis0575-preprocess-oracle.py \
  --dll /absolute/path/to/EgisTouchFP0575.dll \
  --preprocess-source "$PWD/libfprint/libfprint/drivers/egis0575/egis0575-preprocess.c" \
  --corners --corner-stages --repair --self-test --verify-repeat
```

只跑新592项时加`--repair`，并重复指定`--stage`为`repair_pixels`、
`repair_direction`、`repair_interpolate`；不加repair保留原125/105与197/177及其golden。
工具的预算未覆盖记录包含all-one/all-255/dense-large-cluster族的1／2轮，不能将
592项所选通过写成这些极端族也通过。原 oracle 的校准 host 包装只有 C 控制。

上述均为限定合成输入，不是完整WinBio入口、真实Windows采集、Linux硬件兼容性、
FAR／FRR、活体或解锁速度的验证。[后续 v7 运行时实验](eh575-runtime.md)默认关闭。

## 11. 正常采集与 boot 的单帧管线证据

本节沿同一3.7.2.1 UMDF DLL的直接调用和ASM分支核实，不把地址列表拼成算法。
它只闭合离线CPU单帧变换与多帧选帧算法边界（A55C/A30C 已移植为离线纯状态机，见 §11.3b）；
真实USB采样、BIR封装和运行时设备状态机均未接入。

### 11.1 根调用与单帧顺序（静态证据）

正常`16DC0@16ED4`直接调用B078；B078状态20经A928→A55C，状态21经A928→A30C。
这些函数含真实采帧及选最佳循环，不能用成功stub执行。A928取得TLS工作图，
`AAF1`复制选定图后，`AB03`执行contrast140，`AB2F`执行B848两轮修复。
B078成功后`16EE4–16F58`将行倒序复制到输出，保持行内x顺序。

单帧离线入口应从**选定的原始帧、7D04之前**开始：

1. 9394→8D4C最终8F9C；8F9C先B8EC采入新帧，再`9046`调用
   `7D04(&min,NULL,NULL,image,height,width)`。好点统计／坏点填充后，全5356 byte
   减min，按byte回绕。已经过9394的图像不能再作为该原始输入，避免重复minshift。
2. A55C/A30C以ACF4(flag0)反相；source-global33920==0才调用7A34(flag0)角区。
3. AD80观测质量。A30C低质量也可能返回保存的best；**已选帧变换没有boot的60门**，
   不能把这个单帧入口当完整选帧状态机或Linux原生质量门。B078的最终TLS诊断值
   也不保证等于保存best图的AD80结果，离线质量echo不冒充该整回合诊断。
4. 对选定图执行4C74(target140)、B848(mask=calib+14FB,rounds2)，再由根调用翻转。
   离线修复只复用显式padding的host包装。

boot`165F0@166FB`直接调用B014，B014@B053调用A204。A204的顺序为：

1. `A234–A258`取**全图**min并byte减min，不调用7D04，不按mask填坏点。
2. `A266`反相，`A26B`检查33920，等于0才在`A27F`做角区。
3. `A299`调用AD80；`A2A0`为signed `quality>=60`。通过才`A2BE`做contrast140、
   `A2EA`做B848两轮修复；否则A204返回14，B014将非零映为995。
4. `165F0@16703`的最终flip在检查B014返回状态**之前**，故boot质量拒绝也有已变换、
   已翻转的输出。host API计算成功与原生质量拒绝必须分开；真正参数／资源错误才不提交。

### 11.2 输入来源，不是full VDM差分

normal的7D04从calib+14FB读取mask；`7F8A`检查exact1，`7F95–7FA1`将该像素填为
`(uint8_t)(calib[14FA]+1)`。8F9C@9039/9046传的是当前新帧，@9050–905A用第一个
输出min减整帧。离线输入因此是当前raw、只读calibration mask和**fill_mean**，
不是逐像素VDM背景图，也不是cache键`detect_mean`（calib+A）。

`76EC → 9108 → 8100` 进一步闭合了 `calib[14FA]`（`fill_mean`）的硬件来源：
`9108` 先写 11 字节寄存器 `0x09`（`83 24 00 44 0f 08 20 20 00 00 52`，与 Linux
`EGIS0575_CAL_PHASE_1_PACKETS[14]` 一致），再由 `8100` 发送 `63 2c 02 00 15`、
轮询 `60 2d` 并发送 `62 67 03`（`B980(103, 3, v17)`），将第三个返回数据字节
`v17[2]`（即 `62 67 03` 10 字节回复的 `resp[9]`）写入 `calib[0x14FA]`。
同一 `76EC` 内的 `78B4`（`vdm_finger_check_get`）则直接调用 `AD80` 并在
`quality > 185` 时判定手指在传感器上（返回 29），其离线纯函数封装已提供为
`egis0575_p_vdm_finger_check`。`85D0` 的三帧坏点采样硬件序列为：
写 `0x2C = 0x00`，循环 3 次执行写 `0x2D = 0x13 → BC04(0,1,1) → B8EC 读 5356 字节 → 写 0x2D = 0x20`，
完成基础 mask 门后通过 `B980(0x26, 6)`／`BA54(0x26, 6)` 读取、避让坏点并回写 6 字节检测网格；
其中纯 6 字节网格避让算法（`0, +1, -1, ...` 交替平移 + 无解回退 `{0x06, 0x60, 0x05, 0x05, 0x2F, 0x06}`）
已移植为离线纯函数 `egis0575_p_adjust_detect_grid`。
Linux 运行时现已在零额外 USB 流量下采集 `CAL_PHASE_3[0]`（`62 67 03`）`resp[9]` 至 `cal_state`，
v7 可复用现有三帧 `64` 预热读取建 mask；上述 Windows 专用突发序列与 `0x26` 网格回写仍未启用。详见[采样差异](eh575-calibration-evidence.md)。

calib+E的full VDM blob用于快照／cache及`B404/B40C→9324/BBA4`设备写，没有作为
上述CPU标量式输入。boot虚方法读payload到host+4630，再把该图传B014→A204；
boot全图min不需要fill_mean，mask只用于后续repair。不得把host字段偏移套成USB布局。

### 11.3 质量模型移植（AD80）与离线 profile 边界

AD80是独立纯函数，真实Win64签名为signed32返回：
`AD80(const uint8_t *raw103, int32_t *corner4, int32_t *corner8,
uintptr_t ignored_r9, int32_t *mean_optional)`。R9未使用，第五参数是stack指针；
前两个输出是计数，不是min/max。它先copy5356→5910缩放144×80→14E88(mode 0)质量模型，
与7A34的160×80 coherence输入及Engine DLL的六类分类器均不同。

`14E88(mode 0)` 的汇编链现已完整闭合为离线纯模块 `egis0575-preprocess-quality.c`
（`egis0575_p_quality`，固定103×52，只读输入，工作区释放前volatile擦除）：

1. 144×80 均值 `mean >= 245` 时提前返回 `quality=0, corner4=0, corner8=0`（`mean` 仍为原均值）。
2. `5CCC → 5BD0` 将最亮 `11520/8 = 1440` 像素饱和至 255；`55AC → 55CC(a6=0)` 在全灰度
   `0..255` 上运行整数 Otsu 取阈值 `T` 和高组均值 `H`，暗角阈值为 `max(245, H - (H - T)/8)`。
3. 在饱和图上以 `13858` 计算 8 个 16×16 区域均值（注意底/右起点为 `w-17=127`、`h-17=63`，
   内侧起点 `x=31/95`），低于暗角阈值分别计入 `corner4`（前 4 角）和 `corner8`（全 8 块）。
4. 对未饱和的 144×80 缩放图依次做 `box3 → box9 → 1466C(radius 64) → box3 → 13DAC(9×5, min_energy=50)`
   （方向 LUT `35310` 与 `238F0` 129 字节一致，符号判断为 `2*c`）。
5. 统计方向落在 `[4, 116]` 之外的块数 `invalid_dir`；`13C28(threshold=80)` 统计 clipped 3×3
   邻域中 `coherence > 80` 不超过一半的无效块数 `invalid_blocks`。
6. 对每个初始计暗的区域，若其均值 `>= mean` 且对应 tile 的 `coherence < 80`，递减对应计数。
7. 最终 `quality = (invalid_dir >= 30) ? 0 : 256 - (invalid_blocks << 8) / 45`。

`egis0575-preprocess.h` 保留原有接收外供 `quality` 的 `egis0575_p_profile_apply`，同时追加
自包含变体 `egis0575_p_profile_apply_measured`（在 min／反相／可选角区后内部调用
`egis0575_p_quality`，要求 `inputs->quality == 0`，可选返回 `Egis0575PQualityResult`）。
两个入口均仅是离线命名变换，不是模板版本、完整 B078/B014 捕获状态机或运行时输入策略。

### 11.3b 154E8 脊线检测与 A55C/A30C 离线多帧选帧

`A55C`（state 20，最多 5 帧按下确认）与 `A30C`（state 21，最多 10 帧最佳帧选择）的
纯算法与状态机规则现已完整移植为独立离线模块 `egis0575-preprocess-select.c`：

- **`egis0575_p_finger_check`（`0x154E8`）**：
  - `132EC`（`detect_percentage`）：3×3 内部中值滤波（`5358`，边框不变）→ 排除 `>= 240`
    的整数 Otsu（`57B0`）取阈值 `T` 与高组均值 `H`；`T == 0` 返回 `-2`；否则对 `< H`
    清零（`13524`）并执行两次向右下传播（`1341C`），返回 `100 * count(< T) / 5356`。
  - `13604(a4=5)`（`ridge_bands`，`0..12`）：`557C` 取 Otsu（`< 240`）高/低组均值差 `spread`，
    阈值 `t1 = max(18, spread >> 1)`、`t2 = (3 * t1) / 2`，分别在 3 条 5 行水平带
    （`y = 5, 26, 47`）和 3 条 5 列垂直带（`x = 25, 51, 77`）上用 `1355C`（8 点峰谷间距
    `2..5` 的极差）统计 `> t` 的穿越次数（每行/列 `> 4` 通过，每带 `>= 2` 行/列通过）。
- **`egis0575_p_select_init/step/clear`（`A55C` + `A30C`）**：
  - `A55C`：每帧对 min-shifted 图做 NOT + 可选 7A34 → `AD80` → `154E8`；要求
    `quality > 120`、`corner8 - corner4 >= 2`、(`detect_pct <= 50` 时 `31..50` 且
    `ridge_bands >= 4`，`> 50` 时 `ridge_bands >= 6`) 且反相前原图的 `ridge_bands >= 1`；
    通过保存最佳帧并转入 `STAGE_BEST`（返回 `15`），连续 5 帧失败返回 `14`。
  - `A30C`：最多 10 帧，仅当 `quality >= best_quality && corner8 >= best_corner8` 更新胜出帧；
    遇到抬指（`quality < 60`）、满 10 帧、或稳定（`corner8 >= 8 && |prev_q - q| <= 8 && frames >= 2`）
    即结束，并按 `best_corner8 < 8` 设置面积标志位（`<= 1` 置 `1`，`2..7` 置 `8`）。
  - 仍为离线纯状态机，不执行 USB 采样、不接入默认运行时；`egis0575_p_select_clear` 擦除内部缓冲。

### 11.4 离线组合实现与普通门禁

`egis0575-preprocess-profile.c`实现上述两个命名分支；先验证完整descriptor／inputs／
result／图像／cal mask的独立span，再在owned图像副本上执行，全部成功后提交。
失败不修改caller；工作像素在free前volatile擦除，private result和工作descriptor也擦除。
boot质量拒绝是成功计算的native_status14，不等同参数／资源错误。其中
`egis0575_p_profile_apply` 接收外部传入的 `quality`（自身不计算 AD80），
自包含变体 `egis0575_p_profile_apply_measured` 则内部调用 `egis0575_p_quality`。

profile 单测共 69 项（含 2 项混合 reference 的精确 noise 图像／结果 golden），覆盖每条路径的
3/3/3/3/1 分配点失败、caller 不变与 wipe-before-free；180×91 SENSOR 下游仅为离线兼容检查，
不改 308×154 既有运行时输入。全部 10 组 EH575 单测现已纳入当前 **13/13** 普通与 ASan/UBSan
`unit-tests` 门禁及显式泄漏检测；组合对照结果独立记录，不与旧 789/769 计数相加。

### 11.5 混合reference对照与复现

新主入口已独立复现24/24组合对照：两种单帧mode、两种corner gate、noise／mid／bands
三种raw和两种稀疏mask，显式fill_mean／padding轮换。reference用真实pure DLL步骤、
D抽取的统计／全图min／pair扫描及host flip；C直接执行实际编译的profile API。
比较全部5356像素、所有结果字段／stage bits、caller布局、只读cal mask和guards。

含repeat的实际执行为48个fresh runner、248次pure顶层调用（含Otsu／gain诊断），
D statistics24次、unmasked minimum24次、pair32次、host flip48次。每个真实调用仍
受20M指令／3秒和32MiB约束，单runner最大heap127744 byte，没有放宽保护。
组合结果SHA为`3b67d4b976f82869dfef6434499cc59601c737ee3c97b47ad11e1d815be34bf8`。
加入纯 AD80 质量组与 `154E8` 脊线检测组后的工具`720a75687ef978b0789f50ed18f67a4efe83ab7a253fe68c646977862e06ee51`
已独立复现：
- 纯 `154E8`（`--stage finger_check --self-test --verify-repeat`）：**36/36**（18 种合成图 × 含/不含占比）
  真实 DLL 与编译后 `egis0575_p_finger_check` 的 `ridge_bands`、`detect_percentage` 及只读输入全部一致，
  结果 SHA `8f3ac6bc3522c4264ced40e018f6573d312a6a48f6dff1311293a6cc137e09ba`。
- 纯 AD80（`--stage profile_quality --self-test --verify-repeat`）：**18/18** 真实 DLL 与编译后
  `egis0575_p_quality` 的四项标量（`quality`、`corner4`、`corner8`、`mean`）及只读输入全部一致，
  结果 SHA `3d038ceb598c84206dc9e3c58ad4114e6623884ea81d5cb5b04bdd6015b7db3b`（覆盖中间分
  `modular=109`、方向门 `hstripes=0`、暗角扣减 `dark-corners=4/4` 与 `mean>=245`）。
- 24/24 混合 profile 与旧 789/769 结果 SHA 均保持不变；`profile_self_test` 另通过 3/3
  自包含 `egis0575_p_profile_apply_measured` 与混合 DLL 参考的逐像素／全字段一致核对。
- 普通与 ASan/UBSan 完整 `unit-tests` 现均 **13/13**（含 10 组 EH575，新增 13 项
  `egis0575-preprocess-quality` 与 6 项 `egis0575-preprocess-select` 单测），10 组显式泄漏检测与 8/10/20 样本回归均通过。
最终自测继续覆盖四个0/59/60/256的host质量控制（AD80调用0）、
两项API-1原子控制、一项all-bad API-2、四项缺required result拒绝及静态fill／pad控制。
工具不注入allocation failure；对应每个分配点的失败／擦除验证由69项profile及13项quality单测承担。

`profiles.hybrid_profile_agreement=true`仅表示该24个显式输入的混合对照一致；
在 `--profiles`（调用 `egis0575_p_profile_apply`）报告中，`c_quality_computed=false`、
`wrapper_dll_comparison_count=0`、完整profile agreement仍为null——这仅表示该24组混合对照
由oracle注入DLL观测的AD80值给外供质量入口（C侧AD80实现位于独立对拍18/18一致的
`egis0575_p_quality` 与3/3自测一致的 `egis0575_p_profile_apply_measured`）；7D04、B848
和完整捕获／boot wrapper 未包含在该组动态对拍中。缺golden的主入口曾实际退出2，补齐reference
记录后通过，没有删掉该保护或空跑报绿。

旧不带profiles的789/769主入口也实际复现，结果SHA仍精确为
`218f78ee4507f574555bf70be474d4669f2df90cca15df989f8c7cc7d6581dce`；其20个sum／mean
控制不计C覆盖，稠密repair排除仍保留。新profiles使用独立报告，不修改旧results计数。

```sh
uv run --no-project --isolated \
  --with pefile==2024.8.26 --with unicorn==2.1.4 \
  python -I tools/egis0575-preprocess-oracle.py \
  --dll /absolute/path/to/EgisTouchFP0575.dll \
  --preprocess-source "$PWD/libfprint/libfprint/drivers/egis0575/egis0575-preprocess.c" \
  --profiles --profiles-only --self-test --verify-repeat
```

`--profiles-only`下旧legacy计数为0、其native agreement为null是有意的；实际24个
组合结果看`profiles`对象，不应把它们追加到旧DLL-only计数中。

脚本／source须保持在可信仓库目录，DLL在独立解包目录，不能从DLL目录启动解释器。
若在已预热本地缓存的环境中严格离线复现，可在`uv run`中追加`--offline`（或直接使用
已有隔离虚拟环境的`python -I`）。
本阶段仍不接默认录入／验证、新模板或PAM，不代表真实Windows捕获、Linux实机收益
或FAR／FRR验收。
