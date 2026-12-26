# 文档索引 / Documentation Index

驱动随 [cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575) 仓库分发
（`libfprint/` 子树；AUR 同名包）。文档区分历史真机观测、DLL/源码证据与合成回归；
当前 v5 matcher、可选 rescue/原生质量及本地录入策略不代表完整 Windows 移植或安全验收。
开放项集中在 [comparison §9](comparison.md#9-遗留问题) 与
[protocol §10](protocol.md#10-尚未逆向的部分)。

The driver ships from
[cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575)
(the `libfprint/` subtree; same-named AUR package). The documents distinguish
historical hardware observations, DLL/source evidence, and synthetic regressions.
The current v5 matcher, optional rescue/native quality, and local enrollment rules
do not establish a complete Windows port or security acceptance. Open items live in
[comparison §9](comparison.en.md#9-open-items) and
[protocol §10](protocol.en.md#10-not-yet-reverse-engineered).

## 板块一：逆向研究 / Track 1: Reverse engineering

「传感器到底怎么工作、Windows 是怎么驱动它的」

| 文档 / Document | 一句话 / In one line | 中文 | English |
|---|---|---|---|
| USB 通信协议 / USB wire protocol | CET300 命令集全表、初始化/采集序列、Windows 会话实际序列与已知陷阱 / The full CET300 command set, init & capture sequences, the actual Windows session order, known pitfalls | [protocol.md](protocol.md) | [protocol.en.md](protocol.en.md) |
| 引擎系数提取 / Coefficient extraction | 从 vendor DLL 定位并提取 FIR/权重表的完整方法 / Locating and extracting the FIR/weight tables from the vendor DLL | [windows-engine-tables.md](windows-engine-tables.md) | [windows-engine-tables.en.md](windows-engine-tables.en.md) |
| 引擎与前处理逐函数移植 / Engine & preprocessing port | Engine 3.7.1.1 提取/匹配链与 UMDF 3.7.2.1 离线前处理/AD80/154E8/选帧的逐函数移植与模拟器对拍 / Function-level port of Engine 3.7.1.1 extraction/matching and UMDF 3.7.2.1 offline preprocessing/AD80/154E8/selection with emulator differential checks | [windows-engine-pipeline.md](windows-engine-pipeline.md) | Chinese only; full RVA/oracle details live here |
| Windows 录入机制 / Enrollment mechanics | WBF 引擎适配器的采样数三层覆盖、逐帧三道门、20 个可调参数 / The WBF engine adapter's layered sample counts, per-frame gating, 20 tunables | [windows-enrollment.md](windows-enrollment.md) | [windows-enrollment.en.md](windows-enrollment.en.md) |
| AGC 闭环与阈值自适应 / AGC loop & adaptive threshold | 逐帧强度闭环（16 级表 + 0x0f/0x12 寄存器）、验证阈值 −80/+60 防锤击滞回与不可移植论证、model-5 参数表全量 / The per-frame intensity loop (16-level table), the −80/+60 anti-hammering threshold hysteresis and why it does not port, full model-5 parameter table | [windows-agc-threshold.md](windows-agc-threshold.md) | [windows-agc-threshold.en.md](windows-agc-threshold.en.md) |

## 板块二：驱动工程 / Track 2: Driver engineering

「我们据此怎么造的驱动、为什么这样造」

| 文档 / Document | 一句话 / In one line | 中文 | English |
|---|---|---|---|
| 架构对比与决策 / Comparison & decisions | 四实现对比、七个匹配方案失败史、legacy 系数方案与 v5 引擎边界、稳定性工程 / Four-implementation comparison, the seven failed matchers, legacy vs v5 port boundaries, stability work | [comparison.md](comparison.md) | [comparison.en.md](comparison.en.md) |
| 优化计划 / Optimization plan | 逆向结论 → 优化项的路线图与完成状态（工作文档）/ The reverse-engineering-to-optimization roadmap with status (working doc, Chinese) | [optimization-plan.md](optimization-plan.md) | — |
| v7 实验 / Experimental v7 | 校准来源、两种几何、ACK、USB 生命周期和回放结果 / Calibration, geometries, ACKs, USB lifecycle and replay | [eh575-runtime.md](eh575-runtime.md) | [Summary](../README.en.md#local-adaptation-development-unreleased) |
| 校准证据 / Calibration evidence | 标量、采样时序及 B848 的受控对拍 / Scalars, sampling and controlled B848 comparisons | [eh575-calibration-evidence.md](eh575-calibration-evidence.md) | — |
| 身份标注验收 / Labelled verification | 跨机型 FAR/FRR 分组、区间和验收计划 / Grouped rates, intervals and test plans | [eh575-acceptance.md](eh575-acceptance.md) | — |
| 阈值标定报告 / Threshold calibration | 录入相似拒绝阈值的数据分布证据 / The corpus distributions behind the enrollment similarity threshold | [enroll-sim-calibration.txt](enroll-sim-calibration.txt) | — |
| 回馈 FAR 复核报告 / Feedback FAR recheck | 验证模板回馈的离线回放复核与灰区运行定位 / Offline replay recheck of verify-time template feedback, gray-zone runs identified | [verify-feedback-eval.txt](verify-feedback-eval.txt) | — |

## 阅读顺序建议 / Suggested reading order

- **想懂驱动为什么长这样** / to understand the driver:
  protocol → comparison → windows-engine-pipeline → windows-engine-tables
- **想改/调优** / to hack or tune:
  optimization-plan → comparison §6–§7 → 根 README 的环境变量一节 / the env-vars section of the root README
- **只想装来用** / just installing: 仓库 README 的 Install 一节即可 / the Install section of the repo README is enough
