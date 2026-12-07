# Windows 端录入（Enrollment）机制研究

> 英文版：[windows-enrollment.en.md](windows-enrollment.en.md)
>
> 素材：acerdrv v3.7.1.1（EgisTouchFPEngine0575.dll 静态分析）交叉
> refs/EgisTec-EH575 的 2021 版 Ghidra 反编译与真机 EngineAdapter/SensorAdapter
> trace。所有结论标注证据来源；标注"推断"处为反编译语义解读，未逐指令验证。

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
Update(commit, size=169959→169959)`——最后一步即文档已记录的**验证期模板
回馈**（加密注册表 blob 'AE'，169959 字节）。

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
   - `3 = HIGHLY_SIMILARITY`：与池内已有帧过于相似（受
     `SIMILARITY_THRESHOLD` 控制）——**不入池但计数+1**，等效提示
     "换个位置再按"；
   - `4 = REDUNDANT_ACCEPT`：冗余帧策略（`REDUNDANT_*` 参数族）；
   - `2`：特殊路径，走合并/定稿（thunk 产生合并结果并记录尺寸）。
4. 调试模式下每帧可落 `Enroll_Skeleton_%02d` / `Enroll_Orininal_%02d`
   （骨架/原始特征转储，`EnrollmentCount=[%d], FSize=[%d]`）——
   支持**模板保存逐帧特征池化序列**的解读，而非只保留融合单模板；
   与本驱动 12 帧模板库仅作结构层面的类比，不表示格式或录入策略相同。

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

| Windows 做法 | 本驱动现状 | 评估 |
|---|---|---|
| 目标帧数 10/16（型号默认+注册表覆盖） | 固定 12（`EGIS0575_ENROLL_FRAMES`） | 保留 12 是本地策略选择，不是 Windows 配置移植 |
| 逐帧提取质量门（iResult + RejectDetail） | 默认是 Stage-2 NBIS 门（grain/ridge/minutiae、stretch），v5 通过后才运行 engine；显式 `EGIS0575_ENGINE_QUALITY=shadow/native` 时另有原生 model-5 观测/试验替代 | 都有逐帧门，但 synthetic DLL 对拍不等于真机质量或活体验收 |
| **HIGHLY_SIMILARITY：不入池但 CurrentEnrollNum+1**（§3 所观察路径） | legacy 用本地 `egis0575_m_score` 门及精确去重；v5 用本地描述子重叠门；拒绝均不入池、也不推进阶段 | 仅为本地同位置近似；计数语义与 Windows 不同，未复刻完整 HIGHLY_SIMILARITY / REDUNDANT 策略 |
| 变长录入（MIN/MAX_ENROLL_COUNT + MAX_ENROLL_TRY） | 固定 12 阶段；连续拒绝候选上限 4，达到即失败 | libfprint 有 `fpi_device_set_nr_enroll_stages()`；动态阶段数的 fprintd/前端行为仍需验证，不能称为框架静态限制或 Windows 总尝试上限的等价物 |
| 模板保存逐帧特征池 | 12 帧特征模板库 | 仅结构类比，不表示模板格式或策略相同 |
| Commit 前存储容量检查 | fprintd 侧管理 | 不适用 |
| 验证期模板回馈（169959B 'AE' blob） | legacy/v3 有进程内内存近似（默认关，仅 `EGIS0575_VERIFY_FEEDBACK=1` 开启）；v5 未接入该回授，加密磁盘持久化 blob 未移植 | 不是完整 Windows 回馈移植，不建议为未验收回授配置常驻 fprintd；见 comparison §6 |
| 注册表 20 参数可调面 | 仅部分驱动 env vars | 没有完整复刻 Windows 的配置和录入策略面 |

### 6.1 当前候选接纳与失败边界

默认路径都先过 Stage-2 NBIS 门，保持 **12 阶段，每阶段保留首个通过本路径
质量、去重及必要序列化检查的候选**。显式 `EGIS0575_ENGINE_QUALITY=native` 时
仅 v5 使用原生 model-5 class 3 替代 Stage-2；`shadow` 只观测、不改变接纳。
当前没有启用复合质量排名（composite quality rank）、多候选择优或替换已接纳帧；
新增诊断不改变默认规则或门限。

- **legacy / v3**：对已录帧使用 `egis0575_m_score`，默认相似门为 650；
  `EGIS0575_ENROLL_SIM_THRESHOLD` 可调，0 仅关闭该分数门。另有与特征排列
  顺序无关的精确重复检查（位置、方向、描述子一致），即使分数门关闭也拒绝
  精确重复；特征数量不在允许范围内同样拒绝。
- **engine / v5**：使用本地平移桶描述子重叠分：Hamming 预算内的最近邻按位移
  投票，桶内累加 `128 - Hamming distance`，固定门 650。它不是 legacy 分数，
  两者即使数值同为 650，也没有相同尺度的标定依据；legacy 环境变量不控制
  v5 门。v5 没有单独的精确重复检查；提取失败、特征过少或候选 payload
  序列化失败也拒绝。
- **连续拒绝预算**：legacy 的 `EGIS0575_ENROLL_SIM_MAX_REJECTS` 和 v5 的
  `EGIS0575_ENGINE_MAX_REJECTS` 均为本地上限 4。Stage-2 通过后的候选被拒时
  不入池、不推进阶段；前三次通过 `fpi_device_enroll_progress` 报
  `FP_DEVICE_RETRY_GENERAL`，**第四次以 `FP_DEVICE_ERROR_GENERAL` 结束录入**，
  不会放宽门限或强制接纳。接纳候选会清零该路径的连续拒绝计数。
  Stage-2 失败帧继续轮询，不消耗该预算；因此该预算既不是 Stage-2 评估次数，
  也不是整次录入的总按压次数上限。

**历史标定的适用域**：`enroll-sim-calibration.txt` 保存旧 legacy 数据集的
23 次按压 / 130 帧结果：同按压 312 对的 p10=1889，同指跨按压 39 对的最大值
642；650 在这 39 对上误拒 0/39。这只是历史语料上的局部观察，不是真实
FAR/FRR，不证明当前 matcher 的安全性或覆盖提升，也不是 v5 重叠分的标定。

### 6.2 新增主实现诊断（仅观测）

统一的 debug 行以 `Enroll candidate:` 开头，使用以下字段关联候选与决策：

| 字段 | 含义与边界 |
|---|---|
| `action=enroll`、`path=v3/v5`、`stage` | 路径与当前阶段（1 起，总数 12） |
| `candidate` | 当前阶段的 Stage-2 评估计数，含被轮询重试的 Stage-2 失败帧；不是独立按压数或连续拒绝预算 |
| `reason` | `stage2-reject`、`features-low`、`features-high`、`exact-duplicate`、`same-spot`、`engine-extract-failed`、`serialize-failed` 或 `accept`；按实际路径适用，不表示每条路径都有全部拒绝分支 |
| `stage2`、`grain`、`ridge`、`minutiae`、`stretch` | Stage-2 结果（`accept/retry`）、grain 百分比、ridge 像素数、NBIS minutiae 数、p5..p99 stretch 端点；不是 DLL 原生质量判定 |
| `features`、`binarize` | 候选特征数，以及适用时的 engine binarize status；尚未提取或不适用的值用 -1，不代表零特征或 binarize 失败 |
| `similarity`、`threshold`、`pairs`、`matched_stage` | 本路径重叠分、门限、对应配对数与已记录的重叠/重复阶段（1 起，0 表示未记录匹配）；未评估时的零值不证明候选独立，v3/v5 分数不可直接比较 |
| `rejects` | 当前路径连续拒绝计数 / 上限 4；接纳时清零，`stage2-reject` 不增加 |

其中 `features-high`、`exact-duplicate` 是 legacy 分支原因；
`engine-extract-failed`、`serialize-failed` 是 engine 分支原因。
v5 的分数与 pairs 来自同一最高分平移桶，再取已录帧中的最高分；
`binarize` status 仅供观测，不是新增质量门。
`accept` 在清零拒绝预算后记录，表示候选通过当前接纳规则，而非所有候选中的质量最优。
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
- Linux 当前接纳、预算及诊断：`libfprint/libfprint/drivers/egis0575.c` 的
  `enroll_frame_is_usable`、`engine_prepare_enroll_candidate`、`engine_similarity`、
  `enroll_reject_candidate`、`enroll_observe_stage2`、`log_enroll_candidate`。
- 动态录入阶段 API：`libfprint/libfprint/fpi-device.c` 的
  `fpi_device_set_nr_enroll_stages()`；旧 legacy 数据范围见
  [enroll-sim-calibration.txt](enroll-sim-calibration.txt)。
