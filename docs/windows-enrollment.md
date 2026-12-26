# Windows 端录入（Enrollment）机制研究

> 英文版：[windows-enrollment.en.md](windows-enrollment.en.md)
>
> 素材：acerdrv v3.7.1.1（EgisTouchFPEngine0575.dll 静态分析）交叉外部参考仓库
> `refs/EgisTec-EH575`（不随本仓库分发）的 2021 版 Ghidra 反编译与真机 EngineAdapter/SensorAdapter
> trace。所有结论标注证据来源；标注"推断"处为反编译语义解读，未逐指令验证。
>
> Linux 对照版本为已发布版本 **`0.2.5-1`（tag `egis0575-v0.2.5`）**；尚无系统安装后的
> 独立硬件/安全 FAR/FRR 验收（历史单机记录见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)）。
> 下文 Windows 证据限于已记录的 v3.7.1.1/2021 素材，不声称完整 parity。

## 1. 架构位置：WBF 引擎适配器

Windows 侧由 WinBio 框架（WinBio.dll）驱动三个适配器：Sensor（采集）、
Engine（特征提取与匹配）、Storage（模板库）。EgisTouchFPEngine0575.dll
只导出一个符号 `WbioQueryEngineInterface`，其余入口（含录入全家桶）通过
`WINBIO_ENGINE_INTERFACE` 结构体给出。录入相关入口：

| WBF 入口 | Egis 实现（CTouchSensor::） | 说明 |
|---|---|---|
| EngineAdapterCreateEnrollment | EngineAdapterCreateEnrollment | 建录入上下文、定目标帧数 |
| EngineAdapterAcceptSampleData | AcceptSampleData | 每帧独立提取 + 质量门（Purpose=4 为录入；2 为验证） |
| EngineAdapterUpdateEnrollment | EngineAdapterUpdateEnrollment | 相似/冗余判定，决定帧是否入池 |
| EngineAdapterGetEnrollmentStatus | （读上下文状态字段） | 完成度/是否还需采样 |
| EngineAdapterCommitEnrollment | （serialize + StorageAddRecord） | 生成最终模板入库 |
| EngineAdapterQueryExtendedEnrollmentStatus | — | 扩展进度查询 |

真机 trace（EngineAdapter.txt，2021 版 DLL）验证了验证路径的调用序：
`PushDataToEngine → AcceptSampleData（Purpose=2，Extract Finish, iResult=0,
quality）→ IdentifyFeatureSet → Verify: result=0,930 → GetEnrollmentFeature →
Update(commit, size=169959→169959)`——最后一步是验证期的模板更新/回写。
该长度来自合并模板 payload；不能据此把它标成 AE 自适应状态 blob。AE
状态块是另一条配置/状态序列化路径（头部 `0x4541`，固定状态字段），两者的
完整持久化交接仍未在 Linux 端到端复现。

## 2. 目标帧数：三层覆盖

CreateEnrollment 里采样数不是常量，而是三层配置的叠加：

1. **传感器型号默认**（代码内置）：按型号查询（虚调用 +0x98）设参数——
   型号 5 → 10 帧；型号 7/8 → 16 帧；其余 → 16 帧另一组策略位
   （参数 id 0x4bf/0x4bd/0x4cd/0x4b4，推断为 MIN_ENROLL_COUNT 与策略开关）。
2. **WinBio 注册表覆盖**：`HKLM\SOFTWARE\Microsoft\Windows\
   CurrentVersion\WinBio` 的 DWORD 值 `Minimum Fingerprint Samples`——
   仅接受 8..20，越界回落 16，随后按传感器模式 **−2**（普通）或 **−1**
   （另一模式）。字段名 `m_MinEnrollFingerCount`（退出日志打印）。
   该注册表值不存在时保持第 1 层默认。
3. **设备参数覆盖**：打开设备专属注册表键（虚调用 +0xa8 给出键名，
   即 Attach 日志中的 `EgisFP\FPParameters` 家族），枚举键值逐一匹配
   20 个 `ENROLL_CTX_*` 名字（SetEnrollConfig，命中即按 id 注入引擎）。

## 3. 逐帧质量检查（AcceptSampleData → UpdateEnrollment）

每按压一帧：

1. **独立特征提取**：`Extract Finish, iResult=%d, quality=%d`。
   iResult 非 0 → RejectDetail 9 或 7（WinBio BAD_CAPTURE，用户重试，
   不消耗名额）；iResult∈{−6,−3} → E_FAIL。
2. **图像类型检查**（此处保留的 Windows 调用方路径，非无条件门）：
   仅在特征提取成功、`ProcessIdToSessionId` 成功，且进程会话等于
   `WTSGetActiveConsoleSessionId()` 时，`count_image_type_identifier() != 3`
   → RejectDetail 5（BAD_CAPTURE）。这不足以证明该门仅适用于 PBA/登录流程，
   也未证实这些条件是本机帧分类分歧的实际原因。v5 native 的 class 3 适用域
   缺口及有限观测见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。
3. **UpdateEnrollment 判定**（引擎核心，返回码决定帧命运）：
   - `1 = IMAGE_OK`：特征入池，CurrentEnrollNum+1；
   - `3 = HIGHLY_SIMILARITY`：与池内已有帧相似。pinned DLL 的十帧 deterministic pool
     实跑显示该返回码仍继续入池、池计数增加；不能把返回码 3 单独解释成拒绝。
   - `4 = REDUNDANT_ACCEPT`：冗余帧策略（`REDUNDANT_*` 参数族）；完整参数语义和
     总尝试状态仍未完整复现；
   - `2`：特殊路径，走合并/定稿（thunk 产生合并结果并记录尺寸）。
4. 调试模式下每帧可落 `Enroll_Skeleton_%02d` / `Enroll_Orininal_%02d`
   （骨架/原始特征转储，`EnrollmentCount=[%d], FSize=[%d]`）——
   支持**模板保存逐帧特征池化序列**的解读，而非只保留融合单模板；
   与本驱动 v5 finalize 后的 merged feature groups 仅作结构层面的类比，不表示格式或录入策略相同；legacy/v3 仍是本地 12 阶段路径。

## 4. 完成与提交

- **变长录入**：`MIN_ENROLL_COUNT`/`MAX_ENROLL_COUNT` 夹取有效帧数；
  `MAX_ENROLL_TRY` 限制总尝试；`ENROLL_PROGRESS_THRESHOLD` 驱动进度。
  GetEnrollmentStatus 直接读上下文的完成 HRESULT + RejectDetail。
- **CommitEnrollment**：录入上下文 serialize 出模板 blob →
  `WbioStorageAddRecord` 入库；入库前查容量（GetRecordCount vs 上限，
  满则 `WINBIO_E_DATABASE_FULL`）。
- 提交后清上下文（ClearEnrollment）。

## 5. ENROLL_CTX_* 可调参数全表（v3.7.1.1，RVA 0x2e6f0 起 20 个）

| 参数 | 推断语义 |
|---|---|
| ENROLL_POLICY | 总策略开关 |
| MAX_ENROLL_ROTATION | 帧间最大旋转容忍 |
| EXTRACT_SKELETON | 骨架提取模式 |
| MIN_MINUTIAE_COUNT | 每帧最少细点数（质量门） |
| MAX_CANDIDATE_COUNT | 候选帧上限 |
| MAX_ENROLL_TRY | 总尝试次数上限 |
| MIN_ENROLL_COUNT / MAX_ENROLL_COUNT | 有效帧数上下限（变长录入） |
| REDUNDANT_CHECK_START | 从第几帧起启用冗余检查 |
| REDUNDANT_CONTINUOUS_BOUND | 连续冗余判定界 |
| EXTRACT_THRESHOLD | 提取质量阈值 |
| SELECT_COUNT_THRESHOLD | 入选最终模板的帧数阈值 |
| GENERALIZATION_THRESHOLD | 模板泛化/合并阈值 |
| ENROLL_PROGRESS_THRESHOLD | 进度推进阈值 |
| SIMILARITY_THRESHOLD | HIGHLY_SIMILARITY 门 |
| DUPLICATE_THRESHOLD | 重复帧门 |
| REDUNDANT_INPUT_THRESHOLD / _TRYCOUNT_POLICY / _THRESHOLD / _IMAGE_POLICY | 冗余输入策略族 |

默认值在引擎核心构造中按传感器型号设置（见 §2 第 1 层），注册表逐项覆盖。

## 6. 与本驱动的对照与可移植项

0.2.5 新 engine 模板使用 v6 `(yyaay)`，记录 `raw`/默认 `centered` 输入 tag；
验证按已存类型和策略分派，仍兼容历史 v5（raw）与 legacy/v3。**降回 `0.2.3`
可能无法读取新 v6 模板**；升级不要求自动迁移、删除或重录已有可读模板，也不在
engine 与 legacy 之间自动回退。这是 Linux 本地模板边界，不是 Windows 存储兼容性。

| Windows 做法 | 本驱动现状 | 评估 |
|---|---|---|
| 目标帧数 10/16（型号默认+注册表覆盖） | v5 默认 10 个样本；`EGIS0575_ENGINE_SAMPLES` 接受 8..20；legacy/v3 保持 12 阶段 | 型号 5 默认值和有界覆盖已实现；完整 WinBio 注册表和总尝试策略尚未复刻 |
| 逐帧提取质量门（iResult + RejectDetail） | 默认是 Stage-2 NBIS 门（grain/ridge/minutiae、stretch），v5 通过后才运行 engine；显式 `EGIS0575_ENGINE_QUALITY=shadow/native` 时另有原生 model-5 观测/试验替代 | 都有逐帧门，但 synthetic DLL 对拍不等于真机质量或活体验收 |
| **HIGHLY_SIMILARITY：pinned DLL 实跑显示仍入池并推进池计数** | v5 保留通过提取/序列化的相似候选并记录 `highly-similar-pooled`；真正提取、比较或序列化失败才拒绝 | directed pool/finalize 已有 DLL/C 合成夹具；完整 REDUNDANT 策略和总尝试状态仍未移植 |
| 变长录入（MIN/MAX_ENROLL_COUNT + MAX_ENROLL_TRY） | v5 目标可配 8..20；legacy/v3 固定 12；连续拒绝候选上限 4，达到即失败 | libfprint 动态阶段 API 用于当前 v5 目标；这不等价于 Windows 完整总尝试策略 |
| 模板保存逐帧特征池 | v6 保存 v5 pool finalize 后的一个或多个 merged feature group，组内仍是 feature records；历史 v5 保存逐帧 payload | pinned DLL 合成 group 已对拍；不代表 Windows 加密存储或完整策略相同 |
| Commit 前存储容量检查 | fprintd 侧管理 | 不适用 |
| 验证期模板回馈/更新 | legacy/v3 有进程内内存近似（默认关，仅 `EGIS0575_VERIFY_FEEDBACK=1` 开启）；v5 未接入该回授，Windows 的持久化模板与 AE 状态交接均未移植 | 不是完整 Windows 回馈移植；169959B 是 trace 中的合并模板长度，不是 AE 状态大小，不建议为未验收回授配置常驻 fprintd；见 comparison §6 |
| 注册表 20 参数可调面 | 仅部分驱动 env vars | 没有完整复刻 Windows 的配置和录入策略面 |

### 6.1 当前候选接纳与失败边界

**开发分支实验**：`EGIS0575_ENROLL_DIVERSITY=1` 对 model-5 新录入启用同位置重试。每个候选只与各已录帧比较一次，同位置最高分并列时记录最早阶段。重复候选不入池，连续 4 次拒绝或用完目标样本数两倍的候选预算仍未完成时失败。最后一次恰好完成目标可成功。这是 Linux 试验策略；下文的相似入池行为仍为默认。v7 每个完成的选帧窗口只提交一个候选，详情见[运行时实验](eh575-runtime.md)。

默认路径都先过 Stage-2 NBIS 门。legacy/v3 保持 **12 阶段，每阶段保留首个通过本路径
质量、去重及必要序列化检查的候选**；v5 默认目标为 **10 个样本**，可用
`EGIS0575_ENGINE_SAMPLES` 在 8..20 内覆盖。v5 通过 engine 提取和序列化的候选即使被
DLL 派生的同位置 helper 标为高相似，也继续入池；达到目标后运行 directed pool/merge/finalize
并保存 merged feature groups。显式 `EGIS0575_ENGINE_QUALITY=native` 时仅 v5 使用原生
model-5 class 3 替代 Stage-2。`shadow` 只观测，不改变接纳；两者默认关闭。

实时 engine 候选/probe 的特征质量下限仍为 **11**。已存 v5/v6 合法 gallery group
解析下限为 **5** 条 feature records，允许读取合法的合并 group；尺寸、通道、长度、
坐标与取向校验保留。该边界不是降低实时质量门，验证仍要求同一 pair
`votes >= 5 && score >= 660`。

`EGIS0575_ENROLL_SELECT=1` 启用 Linux 端的 v5 录入选帧实验，已包含但默认关闭，
**只影响后续新录入，不修改已有模板**。第一帧通过质量检查后开始计时。同一次按压最多评估 3 帧，后续质量不合格的帧也占用帧数。
只在通过质量检查、提取成功且有足够有效特征的帧中，依次比较下列指标。

1. 有方向的特征在 4×2 网格中占据的格数越多越好，衡量的是单帧内的覆盖。
2. engine 输入中取值为 0 或 255 的像素越少越好。
3. Stage-2 的 `grain` 越低越好。`native` 不计算此项，各帧在此项上同分。
4. 有方向的特征越多越好。全部同分时保留较早的帧。

正常抬指、处理帧时发现 180 ms 窗口或按压回合到期、需要重新申请 USB 接口时，
驱动用已有结果收尾。每次选帧只提交一个候选给现有比较和序列化流程。窗口内没有
可用特征时只计一次拒绝。全零帧、无法确认抬指的异常读数、USB 超时和取消会丢弃
暂存结果。该策略不改变模板格式和判定门限，尚未测量真机识别率。

独立的 `EGIS0575_ADAPTIVE_SETTLE=1` 实验也默认关闭，**仅用于 v5 verify**，不改变
录入选帧；固定非空 `EGIS0575_FINGER_SETTLE_MS` 优先。两项实验均不降低实时质量
或 660/5 验证门，尚无真机识别率或耗时收益验收。

- **legacy / v3**：对已录帧使用 `egis0575_m_score`，默认相似门为 650；
  `EGIS0575_ENROLL_SIM_THRESHOLD` 可调，0 仅关闭该分数门。另有与特征排列
  顺序无关的精确重复检查（位置、方向、描述子一致），即使分数门关闭也拒绝
  精确重复；特征数量不在允许范围内同样拒绝。
- **engine / v5**：逐个已接纳 frame 调用已对拍的 Windows model-5
  same-placement predicate（`FUN_18000d110` → `FUN_18000ab80`）。当前移植保留
  matcher 的 score/votes/rotation/translation，并使用已确认的门：`score >= 240`、
  `votes >= 2`、`abs(dx) < 20`、`abs(dy) < 20`，以及旋转严格落在 0° 附近
  （`rotation < 20` 或 `rotation > 340`）。这不是 v5 验证的 `660/5` 门，也不再
  使用旧的本地平移桶/650 近似；该 helper 现在用于诊断高相似入池和保护真正失败路径。
  通过 engine 提取和序列化的候选会进入 v5 pool，比较或序列化失败 fail-closed；
  提取失败、特征过少和候选 payload 序列化失败会拒绝。达到样本目标后再运行
  directed pool/merge/finalize。
- **连续拒绝预算**：legacy 的 `EGIS0575_ENROLL_SIM_MAX_REJECTS` 和 v5 的
  `EGIS0575_ENGINE_MAX_REJECTS` 均为本地上限 4。Stage-2 通过后的真正拒绝候选
  不入池、不推进阶段；前三次通过 `fpi_device_enroll_progress` 报
  `FP_DEVICE_RETRY_GENERAL`，**第四次以 `FP_DEVICE_ERROR_GENERAL` 结束录入**，
  不会放宽门限或强制接纳。v5 的 `highly-similar-pooled` 候选会入池并推进，
  不消耗该预算。接纳候选会清零该路径的连续拒绝计数。Stage-2 失败帧继续轮询，
  不消耗该预算；因此该预算既不是 Stage-2 评估次数，也不是整次录入的总按压次数上限。

**历史标定的适用域**：`enroll-sim-calibration.txt` 保存旧 legacy 数据集的
23 次按压 / 130 帧结果：同按压 312 对的 p10=1889，同指跨按压 39 对的最大值
642；650 在这 39 对上误拒 0/39。这只是历史语料上的局部观察，不是真实
FAR/FRR，不证明当前 matcher 的安全性或覆盖提升，也不是 v5 重叠分的标定。

### 6.2 主实现录入诊断（仅观测）

启用选帧后，`Enroll selection:` 中的 `selected=i/n` 表示从同一窗口的 n 帧中选中第 i 帧，
0 表示没有可用帧。`cells`、`clipped`、`features` 分别记录占用格数、饱和像素数和有效特征数。
`Enroll candidate:` 记录阶段累计的评估次数及候选决策。

| 字段 | 含义与边界 |
|---|---|
| `action=enroll`、`path=v3/v5/v7`、`stage` | 路径与当前阶段（1 起；legacy/v3 总数 12，model-5 默认总数 10，可由样本配置覆盖；v7 为实验模板） |
| `candidate` | 当前阶段累计评估次数。v3/v5 按帧计，含质量失败和窗口各帧；v7 只在窗口收尾时计一次。 |
| `reason` | `stage2-reject`、`features-low`、`features-high`、`exact-duplicate`、`same-spot`、`highly-similar-pooled`、`engine-extract-failed`、`engine-match-failed`、`serialize-failed` 或 `accept`；v7 另有 `profile-down-failed`（未确认接触）和 `profile-repair-failed`（获选图像处理失败）。 |
| `stage2`、`grain`、`ridge`、`minutiae`、`stretch` | Stage-2 结果（`accept/retry`）、grain 百分比、ridge 像素数、NBIS minutiae 数、p5..p99 stretch 端点；不是 DLL 原生质量判定 |
| `features`、`binarize` | 候选特征数，以及适用时的 engine binarize status；尚未提取或不适用的值用 -1，不代表零特征或 binarize 失败 |
| `match_score`、`threshold`、`pairs`、`matched_stage` | 本路径重叠分、门限、对应配对数与已记录的重叠或重复阶段（1 起，0 表示未记录匹配）。未评估时的零值不证明候选独立，v3/v5 分数不可直接比较 |
| `rejects` | 连续拒绝计数 / 本地上限 4，接纳时清零。v3/v5 轮询中的质量失败不计；v7 获选帧未通过 Stage-2 计一次。 |
| `attempts`、`pooled` | model-5 累计提交给候选检查的次数，以及本次提交入池前已保存的样本数。一个选帧窗口只提交一次。仅在开启 diversity 时 `attempts` 限制总提交次数。 |

其中 `features-high`、`exact-duplicate` 是 legacy 分支原因；
`highly-similar-pooled`、`engine-extract-failed`、`engine-match-failed`、`serialize-failed` 是
engine 分支原因。v5 的分数与 pairs 来自 DLL 对拍的 matcher/same-placement 路径；
`binarize` status 仅供观测，不是新增质量门。
`highly-similar-pooled` 表示候选继续进入 v5 pool，不是拒绝；`accept` 在清零拒绝预算后记录，
表示候选通过当前接纳规则，而非所有候选中的质量最优。
该诊断不转储原始图像或描述子；**统计指标仍可能敏感，不是匿名性或隐私保证**，
也不改变其他独立调试转储功能的边界。新增日志本身不构成真机互操作或安全验收。

## 7. 证据索引

- 导出表仅 1 个符号（WbioQueryEngineInterface）：v3.7.1.1 PE 导出目录。
- 三层采样数：2021 dump `EngineAdapterCreateEnrollment`（RegOpenKeyExA
  "SOFTWARE\\...\\WinBio" + "Minimum Fingerprint Samples"，8≤v<21 否则 16，
  −1/−2 调整；型号 5/7/8 分支设 0x4bf/0x4bd 参数；设备键 SetEnrollConfig）。
- 逐帧质量检查：dump `CTouchSensor::AcceptSampleData`（iResult→RejectDetail
  9/7；提取成功、`ProcessIdToSessionId` 成功且进程会话等于
  `WTSGetActiveConsoleSessionId()` 时，count_image_type_identifier≠3→RejectDetail 5；
  Purpose==4 录入分支、Enroll_Skeleton_%02d 转储）与 `EngineAdapterUpdateEnrollment`
  （IMAGE_OK/HIGHLY_SIMILARITY/REDUNDANT_ACCEPT 三态 + CurrentEnrollNum）。
- 20 参数名：v3.7.1.1 .rdata RVA 0x2e6f0–0x2e988 字符串簇。
- 验证调用序与回馈：`logs/EngineAdapter.txt` / `SensorAdapter.txt` 真机 trace。
- Linux 当前接纳、预算及诊断：`libfprint/libfprint/drivers/egis0575/egis0575.c` 的
  `enroll_frame_is_usable`、`engine_prepare_enroll_candidate`、
  `engine_frame_too_similar`、`enroll_reject_candidate`、`enroll_observe_stage2`、
  `log_enroll_candidate`；v5 helper 为 `egis0575_e_enroll_same_placement`。
- 动态录入阶段 API：`libfprint/libfprint/fpi-device.c` 的
  `fpi_device_set_nr_enroll_stages()`；旧 legacy 数据范围见
  [enroll-sim-calibration.txt](enroll-sim-calibration.txt)。
