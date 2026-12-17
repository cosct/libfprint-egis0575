# Windows 引擎管线逐函数移植与对拍（v3.7.1.1，型号 5）

> Linux 本次发布版本：**`0.2.5-1`（tag `egis0575-v0.2.5`）**；尚无此版系统安装后
> 的独立硬件/安全验收。
> 当前用户已安装 `0.2.4-2`，反馈体验不错；成功/未命中日志缺少逐次身份标签，
> 仅是本机有限体验检查，不是 FAR/FRR 或安全验收。此前独立 `build-check` 记录
> 与当前反馈分开保留在 §8；本文不包含新的 Windows 驱动调查。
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
| cfg[0x21] | 660 | 匹配阈值（Windows 侧另有自适应，见 windows-agc-threshold §3.3） |
| cfg[0x16] | 5 | 最少配对细点数 |
| cfg[0x0a] | 1 | 多候选角度标志 |

输入规约：原始帧 103×52 先面积重采样到 176×88，引擎内部再按 1.75× 双线性
放大到 308×154 后提取。**不是**旧驱动的 2×/206×104。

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
描述子汉明、次优歧义处理和普通分支的状态配对）。阈值 cfg[0x21]=660、最少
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
