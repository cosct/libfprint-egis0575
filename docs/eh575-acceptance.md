# EH575：按身份标注的验证验收

[`tools/egis0575-acceptance.py`](../tools/egis0575-acceptance.py) 只读取显式指定的脱敏 CSV 和可选的验收计划 JSON。它统计一次独立按压对一个指定模板的最终验证结果。无需设备、驱动、第三方 Python 包或网络；不会搜索会话目录、读取模板、运行回放或从分数、日志、是否解锁推断身份。

**目前没有随本文提供真实验收证据。** 示例和自测全部为合成数据。[优化计划](optimization-plan.md) 中的历史记录、同一次按压的多帧、离线特征配对和未标注的反馈回放都不能补充这里的样本量。

## 运行

从仓库根目录执行。自测仅使用内存中的合成边界用例，拒绝与文件参数一起使用。

```sh
python3 tools/egis0575-acceptance.py --self-test
python3 tools/egis0575-acceptance.py --input attempts.csv
python3 tools/egis0575-acceptance.py --input attempts.csv --requirements plan.json
```

数据模式向标准输出写一份 JSON。没有计划时，`status=report_only`、退出码 0 只表示报告已生成。提供计划时，`requirements_unmet`（退出码 1）列出 `issues`；`requirements_met`（退出码 0）只表示**提供的表格**满足这份计划的数值和覆盖要求。参数、输入或计划格式错误退出 2，不输出部分统计。自测退出码 0/1 分别表示测试成功/失败。

## 一行一个预先登记的验证名额

UTF-8 CSV，无 BOM，列序固定，大小写敏感。下例可直接另存为 `attempts.csv`。不要把真实表格或别名映射放进仓库。

```csv
source,model,build,template_config,policy,condition,template_id,enroll_session,enroll_subject,enroll_finger,session,subject,finger,attempt_id,press_id,truth,result
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a1,p1,genuine,accept
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a2,p2,genuine,reject
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a3,p3,genuine,retry
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a4,-,genuine,missing
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a5,p5,genuine,no_capture
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f1,a6,p6,genuine,indeterminate
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v2,s1,f2,a7,p7,other_finger,accept
synthetic,m1,b1,v6-centered-n10-sel0,fixed250,center,t1,v1,s1,f1,v3,s2,f1,a8,p8,other_subject,reject
```

| 列 | 含义和约束 |
| --- | --- |
| `source` | 全表统一为 `real` 或 `synthetic`。`real` 是提供者对已授权、脱敏、身份已核实、独立实测记录的声明。禁止混合来源，禁止把合成或回放记录改标为实测。 |
| `model,build,template_config,policy,condition` | 分别标识机型、构建、录入及模板配置、验证策略、按压条件。五列共同分组，逐组报告，无跨组总率。均用 1–64 位小写 ASCII 字母或数字开头的标签，后续可含 `._-`，禁用 `unknown/none/null/na/unspecified`。 |
| `template_id,enroll_session,enroll_subject,enroll_finger` | 目标模板 `t`、录入会话 `v`、所属受试者 `s`、手指 `f`。模板别名绑定至同一机型、模板配置、录入会话和所属指。重新录入须换模板别名。 |
| `session,subject,finger` | 本次验证会话 `v`、实际按压者 `s`、实际手指 `f`；`missing` 保留原计划身份。每个会话只对应一个机型、一个人和一个用途（录入或验证）。验证必须在独立于录入的会话进行。 |
| `attempt_id,press_id` | 预先分配的名额 `a`，实际物理按压 `p`。两者各自全表唯一，即使策略不同也禁止重复按压编号。仅 `missing` 必须填 `press_id=-`。 |
| `truth` | 独立核实的身份类别：`genuine` 同人同指，`other_finger` 同人异指，`other_subject` 不同人（即使两人指别名相同）。必须与两侧身份一致；没有标签或标签矛盾会拒绝整表。 |
| `result` | 一次验证的实际终态，取值见下表。不能用帧质量、单帧命中、票数、相似度、界面最终解锁等代替。 |

别名为表中单字母前缀加 1–12 位无前导零的正整数，例如 `s1`、`v14`。同一研究内人和会话的别名保持稳定；手指按 `(subject, finger)` 识别。禁止附加自由文本、账号、姓名、序列号、原始时间戳、图像、指纹特征、模板、调试日志等列。只使用脱敏分组标签；报告会显示五个分组标签和计划，隐藏个人、会话、模板及按压编号。小组计数仍可能敏感，分享前单独审查。

### 终态和分母

| `result` | 如何登记 | 进入 FAR/FRR 分母 |
| --- | --- | --- |
| `accept` | 本次验证明确接受目标模板 | 是 |
| `reject` | 明确拒绝或 `NO_MATCH` | 是 |
| `retry` | 驱动明确要求重新尝试，包括没有有效 probe 时给出的重试。保留本次；抬指后的新尝试另登记。 | 否 |
| `missing` | 计划漏采，无法确认发生过独立按压。保留原名额，不虚构按压。 | 否 |
| `no_capture` | 确认按压，但明确采集失败且未给出上述三种终态 | 否 |
| `indeterminate` | 确认按压及身份，但取消、异常或结果记录缺失，无法确定最终判决 | 否 |

每组下有 `genuine`、`other_finger`、`other_subject` 三组独立计数，均列出 `slots`、完整 `outcomes` 和 `decisions = accept + reject`。同指 FRR 为 `reject / decisions`；同人异指与跨人 FAR 分别计算 `accept / decisions`，避免改变两种异指尝试的比例就能掩盖误受。`errors` 是对应分子，`rate` 是 0–1 比例。`retry_rate = retry / slots`；`slots` 包括所有非判决名额。`decision_coverage` 仅统计有明确判决的模板、受试者、手指和验证会话。

`ci95` 为基于 `decisions` 的双侧 95% Wilson 得分区间；无判决时 `rate` 和 `ci95` 均为 `null`，无名额时 `retry_rate` 也为 `null`。上例中同指 6 个名额只有 2 个判决，FRR 为 1/2，区间约 `[0.09453, 0.90547]`，重试比例 1/6；同人异指 FAR 为 1/1，跨人 FAR 为 0/1，后者上界仍约 0.79345。

## 预先制定验收计划

以下 `plan.json` **仅作格式及样本量演示**。仓库未据此确定发布门槛。用上面的合成表执行带计划的命令应退出 1，即使合成表补足了所有数量也不能满足真实来源要求。

```json
{
  "models": ["m1", "m2"],
  "build": "b1",
  "template_config": "v6-centered-n10-sel0",
  "policy": "fixed250",
  "conditions": ["center", "offset"],
  "planned": {"genuine": 500, "other_finger": 4000, "other_subject": 4000},
  "min_subjects": 20,
  "min_sessions_per_subject": 2,
  "max_far": 0.001,
  "max_frr": 0.05,
  "max_retry_rate": 0.02
}
```

所有键必填且不允许未知键或重复键。每份计划固定一个构建、模板配置和策略，覆盖 `models × conditions`（至少两款不同机型、一个条件，均不重复）。缺组、多组或混入其他策略都不能满足计划。不同策略可在无计划模式下分组查看；正式验收对各预定策略分别提供完整表格和计划。

每个机型、每个条件下的**每种身份类别**都要单独满足：

1. `slots` 与对应的 `planned` 整数完全相符；不得有 `missing`、`no_capture` 或 `indeterminate`。观测重试比例不得超过 `max_retry_rate`。例如 4000 个名额、上限 0.02 时，至少要有 3920 个判决。
2. 目标和按压者两侧各至少有 `min_subjects` 名不同受试者；每位有判决的按压者至少来自 `min_sessions_per_subject` 次验证会话。两项下限均为不小于 2 的整数，计划名额至少是两者的乘积。非判决行不能补足覆盖。
3. 双侧区间**上界**不超过 `max_frr`（同指）或 `max_far`（两类异指分别核对），不按显示精度舍入。三个率上限均为 `[0, 1)` 的比例。无判决不能达标。零错误时上界为 `z² / (n + z²)`，`z ≈ 1.96`；0/100 的上界仍约 3.70%，要使上界不超过 0.1%，即使零错误也至少需要 3838 次独立判决。

## 后续采集与证据边界

1. 获得单独授权和知情同意后，先锁定构建、设备分层、样本量、门槛、随机顺序、终止规则和受试者覆盖；将计划及编号清单保存在受控位置。个人对应关系与统计表分离保管。统计表不能证明授权、别名真实性、全量留存或实际独立性。
2. 机型指不同硬件型号。为每个分组标签建立冻结的非个人配置表：记录模板版本、输入（如 v5 raw、v6 raw/centered、[v7 profile-308 或 profile-180](eh575-runtime.md)）、录入样本数、选帧和同位置重试开关，以及验证的等待、质量、匹配门限、rescue、反馈等实际设置。设置变化即换标签。先固定模板比较等待策略；比较录入选帧或几何时另行录入并固定验证策略。居中与偏移分开。
3. 在独立会话中安排多名受试者，平衡各受试者、手指、日期和三类验证名额，交错执行。先记录身份，再观察本次终态。一次按压可含多帧、多个 probe、多个 gallery 比较，**只登记一行**。重新抬指后才可开始另一独立按压，不能把重放、重复比较或重新编号当新样本。不得为了补足正确判决而删除重试、漏采或错误。
4. 对照预登记清单逐项核销。已知名额但未采到按压时填 `missing`；观察到按压却无法核实身份时暂停验收、核查原记录，不能凭计划身份猜测实际手指。工具能检查重复编号和计划数量差异，无法识别被重新编号的同一按压或等量替换。检查完成前不得发布验收结论。
5. 这些是**给定有判决条件下**的按压级指标，不衡量录入失败、多个重试后的整次登录体验或活体检测。剔除非判决会引入选择偏差，需同时审查各类非判决计数。Wilson 区间假设独立二项试验；同一人、手指、模板或会话反复使用可能导致相关性和区间过窄。区间逐项给出，未校正多重比较。正式发布前还需独立复核采样代表性、聚类效应和多组联合风险，不能将工具退出码当作硬件或安全认证。
