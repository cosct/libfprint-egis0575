# EH575 当前优化计划与验收边界

本文件描述 `0.2.3` 变更和下一步工作；尚未在测试主机系统安装，安全验收未完成。它不把历史单机数字当作 FAR/FRR 证明，也不把 Windows DLL 的局部移植写成完整 parity。

## 当前实现

- 采集：EH575 采用 press snapshot，原始帧为 103×52；当前驱动使用全宽 103 列。每 claim 的本地防护预算为 200 次读帧，计数跨 action 保留；仅成功的首次 claim 或 re-claim 清零，action reset 不重置该预算。这不是已证实的硬件读帧上限。
- 背景：有背景时使用 `ABS(value-background)>15` 检测变化，图像使用 `CLAMP(128+value-background,0,255)`；无背景时保留原值。启动需要连续 3 个低扩散空闲帧建立基线。
- 校准：每个新 action 运行完整的校准读取、复位、上传链。有效校准块只作为 `last_session_cal` fallback；模板内嵌校准和上一会话副本都要经过完整复位链和首帧检查。
- 图像质量：中值去噪、p5..p99 stretch、grain/ridge/minutiae Stage-2 NBIS 门。Stage-2 失败帧继续轮询，不推进录入阶段，也不消耗下述连续拒绝候选预算。
- 新录入默认 v5：`EGIS0575_ENGINE` 未设置或为空时选择 v5；精确 `=0` 才选择 legacy/v3，精确 `=1` 显式选择 v5，其他非空值告警后仍用 v5。验证始终按已存模板类型分派；不自动转换、迁移或删除现有模板，也不在 v5 与 legacy/v3 之间自动回退。
- v3 legacy 路径：本地 tuple `(yaa(qqyay)ay)`，匹配门是旧路径的 `335/150` 族；旧 v1/v2 报 `DATA_INVALID`，仅由用户决定后手动删除旧录入并重录。录入同位置近似使用 `egis0575_m_score`，默认门 650，`EGIS0575_ENROLL_SIM_THRESHOLD` 可调，0 仅关闭分数门；另有与特征排列顺序无关的精确重复检查，分数门关闭时仍有效。
- v5 engine 路径：模板为 `(y aay)`，每帧保存型号 5 engine 序列化 feature payload。驱动判决保持 `votes >= 5 && score >= 660`；达到该门的单个 probe 会立即成功收尾，未达到时最多收集 6 个 probe。录入去重使用本地平移桶描述子重叠分（桶内累加 `128 - Hamming distance`），固定门 650，不受 legacy 环境变量控制；与 legacy 650 没有相同尺度的标定依据。
- v5 matcher 已实现 Windows `FUN_18000ab80` 的普通分支和 `FUN_18000a6c0` 的图像重算 rescue：gallery 顺序最近/次近邻、完整 Hamming 距离配合 `115` 最佳距离门、`700/1024` 歧义门、碰撞替换、唯一 probe、角度/位置模式、未匹配扣分和重算描述子均有 DLL 合成对拍。驱动仅在验证期显式 `EGIS0575_ENGINE_RESCUE=1` 时保留 probe 图像上下文；默认 feature-record 路径不改变模板格式。
- v5 默认仍先运行 Stage-2 NBIS 门，再从同一 raw frame 运行 engine；设置 `EGIS0575_ENGINE_QUALITY=shadow` 只观测原生质量分类，`native` 才以原生 model-5 class 3 替代 v5 Stage-2 门。两种开关都默认关闭。本轮 shadow 中 5 张成功匹配帧全部为非 3 类，当前 native 规则会挡住这些帧，故暂停替换；Windows 原调用另有活动控制台会话条件，不能把 Linux 的无条件 class-3-only 门视为完整对齐。具体证据及限制见 [本轮本机验证](windows-engine-pipeline.md#8-local-hardware-checks)。
- 录入保持 12 阶段，每阶段保留首个通过本路径质量、去重及必要序列化检查的候选；未启用复合质量排名（composite quality rank）、多候选择优或已接纳帧替换。libfprint 有 `fpi_device_set_nr_enroll_stages()`；保留 12 是本地选择，动态阶段数的 fprintd/前端行为仍需验证，不是框架只能静态设置。
- 两条录入路径各使用本地连续拒绝候选预算 4：Stage-2 通过后的候选因本路径特征数量、去重、engine 提取或序列化检查失败而拒绝时，不入池、不推进阶段；前三次报 `FP_DEVICE_RETRY_GENERAL`，第四次以 `FP_DEVICE_ERROR_GENERAL` 结束录入，绝不强制接纳，接纳候选后清零。它不是总尝试次数上限，也不是 Windows `MAX_ENROLL_TRY` / `REDUNDANT_*` 的完整复刻；Windows 已观察的 `HIGHLY_SIMILARITY` 不入池但计数增加，与 Linux 拒绝时不推进阶段不同。
- feedback、second chance、AGC 默认关闭，只能由精确环境变量 `=1` 显式打开。
- 电源和生命周期：EH575 禁用 runtime autosuspend；捕获结束有 shutdown；cancel、close、校准超时和长时间轮询有边界处理。

## 近期已完成

- Windows 型号 5 提取链已在 `libfprint/libfprint/drivers/egis0575-engine.c` 逐函数移植，并有合成 golden vectors。
- issue #1 中发现的双向背景差分和 signed remap 已进入当前驱动。
- PR #3 的跨 action 校准 reset/fallback 方向已进入当前驱动。
- v5 payload 解析已有尺寸、通道、记录长度、特征数量和版本校验。
- 录入不可用/重复候选使用上述连续拒绝上限；Stage-2 轮询失败不计入该预算。
- v5 verify 在任一有效 probe 对 gallery 达到 `votes >= 5 && score >= 660` 时逐帧成功收尾。已开始的按压回合若抬指或在收到帧时触发 1400ms 回合超时：存在至少一个有效 probe 但没有通过 pair 时为 `NO_MATCH`（包括零票/低票）；没有有效 probe 时为 `RETRY`。真正尚未开始接触的 idle verify 保持等待。该 1400ms 检查不是包含 USB、校准和关闭的全 action deadline。取消或异常后的 engine gallery/probes/raw 会在下一次非 VERIFY action 前清理，避免残留状态进入录入或 capture。
- v5 engine 的 success/no-match/retry 已抽成纯 verdict 规则并有边界测试；所有 pair 的最大 votes 独立于最高 score pair 记录。普通 v3 的 335/150 判决仍是另一套路径。

## 录入候选可观测性（当前主实现）

统一 debug 行 `Enroll candidate:` 仅记录观测，不改变门限、12 阶段或首个合格非重复候选即接纳的策略：

- 上下文：`action=enroll`、`path=v3/v5`、`stage=N/12` 和 `candidate`。后者是当前阶段的 **Stage-2 评估计数**，包含 Stage-2 失败后继续轮询的帧，不是独立按压数或拒绝预算。
- 原因：`reason=stage2-reject/features-low/features-high/exact-duplicate/same-spot/engine-extract-failed/serialize-failed/accept`。`features-high`、`exact-duplicate` 适用于 legacy；`engine-extract-failed`、`serialize-failed` 适用于 engine。v5 使用同位置重叠门，没有单独的精确重复检查。
- 质量：`stage2=accept/retry`、`grain` 百分比、`ridge` 像素数、NBIS `minutiae` 数、p5..p99 `stretch` 端点；另记 `features` 和适用时的 engine `binarize` status。未提取或不适用的值为 -1；binarize status 是观测字段，不是新增质量门，也不能据此声称与 DLL 原生质量等价。
- 重叠：`similarity`、`threshold`、`pairs`、`matched_stage` 关联当前路径的分数、门限、对应配对数与已记录的重叠/重复阶段（1 起，0 表示未记录匹配）。v5 分数与 pairs 来自同一最高分平移桶，再取已录帧中的最高分；不能将该分数与 legacy 分数横向比较。尚未评估时的零值也不是候选独立性的证明。
- 预算：`rejects=N/4` 是本路径连续拒绝计数。`stage2-reject` 只增加 Stage-2 评估计数，不消耗该预算；`accept` 在清零预算后记录。第四个被拒候选终止录入，不存在“拒绝四次后照收”。

该诊断不转储原始图像或描述子，但指标仍可能敏感，不能宣称匿名或隐私无风险；其他独立调试转储功能不由此关闭。

历史 `enroll-sim-calibration.txt` 的 23 次按压 / 130 帧仅对应旧 legacy 数据集：同按压 312 对的 p10=1889，同指跨按压 39 对最大 642，650 对后者误拒 0/39。它不是当前 matcher 的安全证明，不是真实 FAR/FRR，更不是 v5 重叠分或两个 650 同尺度的标定。

证据锚：本地 `libfprint/libfprint/drivers/egis0575.c` 的 `log_enroll_candidate`、`enroll_observe_stage2`、`enroll_reject_candidate`、`enroll_frame_is_usable`、`engine_prepare_enroll_candidate` 和 `engine_similarity`；动态阶段 API 见 `libfprint/libfprint/fpi-device.c`。Windows 观察及差异见 [windows-enrollment.md](windows-enrollment.md) §3/§6。以上是源代码/既有文档范围内的描述，不替代真机验收。

## 下一步

1. **模板和生命周期测试**：继续补齐 v5 payload round-trip、截断、错误 header、错误尺寸、异常 count、dispatch、cancel/dispose 和短 probe finalize 的纯合成测试。
2. **采集质量可观测性验收**：在授权回归中核对上述录入原因、每阶段 Stage-2 评估计数和连续拒绝预算；结合已有 engine 的 probe/gallery 数、best score/votes 诊断定位失败，不改变门限，也不因新增日志就宣称真机验收完成。
3. **质量选择优化（研究，未启用）**：研究在固定门限下保留更高质量的录入帧和 probe 帧，优先使用现有 Stage-2/原生质量观测和日志，不放宽 minutiae、特征数量或匹配阈值。复合质量排名尚未实现为接纳策略，当前仍保留首个合格非重复候选；原生 class 3 对拍不等于真机质量或活体能力通过。
4. **真实设备验收（部分完成）**：本机 SFX14-41G 已用独立 v5 模板检查默认质量路由、shadow、rescue 开启和取消收尾，见 [限定结果](windows-engine-pipeline.md#8-local-hardware-checks)。仍缺同序 rescue 关闭对照、跨设备与 fprintd/PAM 集成验收；用户选择暂时保留默认配置、不继续开关实验。native 替换因 shadow 分歧暂停，AGC 也未验证。未修改系统安装或 PAM。原始帧和模板不入仓库，统计按需记录并审查后分享；指标仍可能敏感，不能保证匿名。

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
meson test -C build-ci --suite=unit-tests --print-errorlogs
meson test -C build-ci egis0575 egis0575-matcher egis0575-engine egis0575-quality --print-errorlogs
make -C tools egis0575-feedback-eval
./tools/egis0575-feedback-eval --self-test
python3 scripts/egis_matcher.py --self-test
```

sanitizer 构建执行同一组 EH575 测试。introspection/umockdev 回放、真实 USB、fprintd 全链路和安装后包验证属于独立环境，当前不由合成门禁替代。
