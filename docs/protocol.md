# EgisTec EH575 (1c7a:0575) USB 通信协议

> **安全 / SECURITY：历史版本已报告实际误接受。** 用户曾在本地 `0.2.2-1.1`
> 上用不同/未录入手指也得到 `fprintd verify-match`。确切根因尚未证实，该历史
> 版本不安全，不应依赖其认证。此警告取代旧 KDE 级/安全已验证的全局结论。
> **当前用户已安装 `0.2.4-2`，反馈体验不错**；成功/未命中日志缺少逐次身份
> 标签，仅是本机有限体验检查，不是 FAR/FRR 或安全验收。
> **本次发布版本为 `0.2.5-1`（tag `egis0575-v0.2.5`）；尚无此版系统安装后的
> 独立硬件/安全验收。**
> 此前独立 `build-check` + 新 v5 模板检查时主机安装 `0.2.2-10`、`0.2.3` 尚未
> 系统安装，且系统库/PAM 未改动；这些是历史快照，不是当前状态或上述报告版本。
> 详见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。
> 安全验收未完成；历史统计不适用于新预处理/匹配器，重录本身也不是安全证明。
>
> **协议证据与修复状态分开**：下文四源比对及标注日期的 USB 真机观测保留为
> 协议基准；本轮背景/录入门、v3 legacy 路径和 v5 engine 路径均有代码与合成测试。
> 驱动、legacy matcher、engine 提取/matcher/rescue、原生质量、离线工具及 Python
> 合成策略自检通过，单测套件也有 ASan/UBSan 通过记录。合成测试不等于真机/FAR
> 证明；legacy/v3 的 335/150/650 保留但未重标定。v5 保持 5/660；图像重算 rescue
> 仅使用验证期实时 probe 图像，原生质量提供 shadow/native 路由，两者都默认关闭、
> 仅以显式试验开关启用，不改变 v5 模板格式。
> 驱动随 [cosct/libfprint-egis0575](https://github.com/cosct/libfprint-egis0575)
> （`libfprint/` 子树）分发；本轮主机经 DMI 核对为 Acer Swift SFX14-41G（EH575），
> 不是 SF314-43/-59 验收，单机有限检查不能证明普遍修好。
> [English version](protocol.en.md)

四源交叉验证：topni1 fork（真机验证）、Animeshz 逆向档案（pcap + Ghidra）、
championswimmer EH577 工程（2026-06 最新）、python-egistec-eh575（独立实现）。

## 1. 传输层

| 项目 | 值 |
|---|---|
| 接口 | #0（vendor-specific 0xFF/0xFF/0x00） |
| 命令端点 | bulk OUT `0x01` |
| 响应端点 | bulk IN `0x82` |
| 中断端点 | EH577 有 `0x83`/`0x84`；**Windows 在线会话实测未使用**（§7），忽略 |
| 传输模式 | 一写一读（命令 → 镜像长度响应），无控制传输 |

## 2. 命令与响应格式

- 命令以 ASCII `EGIS`（`45 47 49 53`）开头，后跟"寄存器风格"字节
  （CET300 命令集，语义来自 v3.7.1.1 UMDF 驱动 EgisTouchFP0575.dll
  反编译交叉 2021 真机 pcap，2026-09-13 定案）：
  - `60 aa` — 寄存器单字节读/状态查询（数据在 `resp[5]`，轮询机制）
  - `61 aa vv` — 寄存器单字节写（`61 0a/0b/0c` 为 AGC/曝光，值运行时动态）
  - `62 aa nn data` — 寄存器块写（数据内联，长度 nn）
  - `63 aa nn …` — 寄存器块读/参数块（9–18 字节）
  - `71 …` — **检测模式参数块**：`71 45 06 00 XX 87 13 00 03` 出现在
    AGC 寄存器写之后、`60 01` 手指轮询开始之前（对应 DLL 的
    SetDetectModeParameters；第 5 字节 XX 为 et5xx_fetch_dynamic_intensity
    算出的动态强度值，实测同机型跨会话 0xb9/0xbe——该逐帧 AGC 闭环的
    完整算法与 16 级强度表见
    [windows-agc-threshold.md](windows-agc-threshold.md)）；短块
    `71 02 02 01 0c` 在重武装（POST_REPEAT）路径
  - `72 hh ll` — **块读**（hh ll = 字节数大端）：`72 14 ec` 即读 5356 字节
  - `73 hh ll` — **块写**（hh ll = 字节数大端）：`73 14 ec` 即宣告将写
    5356 字节，7 字节响应是块写头 ack，随后主机写数据再收 7 字节确认。
    **不是校准专用命令**——EH577 PRE_INIT 里的 `73 14 ec` 短响应即此义
    （§10 旧疑问已解）
  - `97 00 00` — 传感器复位（响应须 `SIGE` 且状态字节==1）；Windows 仅在
    恢复路径发送（vmware-5 会话 1 次）
  - 存在于 v3.7.1.1 DLL 但从未在 2021 pcap 上线（版本差异或备用路径）：
    `80 sub nn`/`81 hh ll`（256 字节粒度块读）、`90 00`、`98 00`（纯写）、
    `99 01/02/04`（数据内联一包发出的块写变体）
- 响应以 `SIGE`（`53 49 47 45`）开头，长度与命令相同（例外见下）
- 关键例外命令：
  - `64 14 ec` → 读一帧图像，**5356 字节**（103×52）
  - `72 14 ec` → 读校准块，**5356 字节**
  - `73 14 ec` → 块写头（见上）
- 响应状态位：多数命令的 `resp[5]` 是状态/进度值（见 §4 轮询）
- 已知笔误更正：`63 01 02 0f 03` 的响应是 **9 字节**（topni1 表写 7；读 7 会 overflow）

## 3. 图像几何（已定案）

- 原始帧 5356 字节 = 103 列 × 52 行，行主序、103 字节步长
- **EH575 无死区列**（2026-09-12 数据集分析定案）：600 帧列活跃度统计，
  全部 103 列非零率 100%、跨帧 std 11–20。EH577 存在的 33 列硬零死区
  （其真实有效区 70×52）在 EH575 **不存在**，全宽 103 直接可用
- 像素极性：指纹图像 `FPI_IMAGE_COLORS_INVERTED`
- EH575 空帧特性：满幅低强度内容（全部 5356 像素在 15–150 灰度），
  与 EH577 的"无指帧仅 ~173 活动像素"完全不同——区分度来自背景扣除后
  的 coverage；raw-finger-pixels 只作 sanity 下限（空帧 ~5356，按压时
  反而下降，<5300 还是健康看门狗的弱按压信号），见 §6 的三门判据

## 4. 初始化序列

### A. 校准流程（topni1 流程；EH575 出图的**必要条件**，生产路径）

```
A. 每个新 action 重新完整初始化（旧有效块仅保存为 last_session_cal fallback）
   0. PRE_RESET_PACKETS（既有 3 包，含 97 00 00）
      → 轮询 60 00 直到 resp[5]!=0x00，再开始读链
   1. PHASE_1（16 包，含寄存器配置 + AGC 设置）
   2. 轮询 60 2d 直到 resp[5]==0x05
   3. PHASE_3（2 包：62 67 03 / 63 33 03 73 10 01）
   4. 轮询 60 35 直到 resp[5]==0x00
   5. PHASE_5（4 包）
   6. 72 14 ec → 读 5356 字节校准块
   校准块损坏检测：尾部若出现 ≥100 个相同字节（实测 0x3f）则丢弃重试
B. 复位 + 上传校准
   7. PRE_RESET（3 包，末包 97 00 00 复位）
   8. 轮询 60 00 直到 resp[5]!=0x00（复位完成）
   9. POST_RESET（13 包）
  10. 73 14 ec → 写 5356 字节校准数据 → 读 7 字节确认
  11. POST_CALIBRATION（20 包，末包 64 14 ec 顺便收一帧预热）
```

### B. PRE_INIT/POST_INIT 流程（EH577 路线；EH575 上**不可用**）

Animeshz/championswimmer 的替代流程：PRE_INIT(29 包) → POST_INIT(18 包+帧)。
EH575 语义：POST_INIT[1]（`60 01 fc`）响应为 `SIGE 01 01 01` 时表示"需要
预初始化"，跳回 PRE_INIT 重跑（这是 EH575 的本义错误处理）。

**2026-09-12 真机验证结论**：EH575 走 B 路线时全部命令正确应答、
`64 14 ec` 稳定回 5356 字节，但**帧内容全零**——校准上传是 EH575 出图的
必要条件。topni1 的校准流程本质上是把 PRE_INIT 的寄存器写入和校准数据
获取拆开、显式化了。另证实 `73 14 ec` 裸发（不跟 5356 字节数据）第一次
得 507ms 全零响应、第二次直接挂死传输。驱动中 B 路线仅保留为
`EGIS0575_SKIP_CALIBRATION=1` 的 A/B 实验路径。python 实现有第三套等价
序列（rearm 8 包）。

### C. Windows 会话实际序列（2026-09-13 pcap 复盘，vmware-1 锁屏会话）

Windows 完整会话初始化只有 **8 条命令 + 5356 字节校准上传**，之后直接
进入帧循环——**不跑 A 的标定链（PHASE_1/3/5）、不读校准（72 全 0 次）、
不复位（97 仅恢复场景 1 次）**：

```
1  60 00 00 / 60 01 00          唤醒探测
2  61 0a f4 / 61 0c 44 / 61 50 03   AGC/曝光寄存器（动态值）
3  73 14 ec + 5356B OUT         上传【缓存的】校准块（每会话 1 次）
4  60 40 ec                     轮询校准消化完成
5  63 09 0b 83 24 … / 63 26 06 06 …  参数块（帧循环配置）
6  61 23/24/20/21 …             4 个寄存器写
7  → REPEAT 帧循环（632c→602d→6267→600f→632c→6000→64 14 ec）
```

**校准持久化的真相（§10 旧疑问已解）**：Windows 把 5356 字节校准块
持久化在**主机侧**（EgisFP 注册表/数据库缓存），每会话用 `73 14 ec`
直接上传——传感器 NVM 不参与、没有"烧写"命令，10 个 pcap 会话 72 读
均为 0。传感器上电后固件自行运行内置标定（DLL 字符串佐证：
fp_tz_secure_pre_calibrate、tz_calibrate_dvr、et5xx_calibrate_bad_pixel、
Zone1/Zone2 坏点统计、vdm hw/target mean），topni1 的 A 链正是把这个
结果读出来（72）再显式回传。我们的驱动最初与 topni1 同型（每 open 现读现传）；
v0.2.1 曾采用跨 close 主机缓存、后续 open 直接上传的快路径，现已撤回为
**仅作恢复 fallback**：每个新 action 把旧有效块保存到 `last_session_cal`，
再运行 reset/poll/read/reset/upload 完整链，不以旧缓存跳过现场读取。
precal reset 复用既有 `PRE_RESET_PACKETS` 与 `60 00` 完成轮询，不另造复位包。
同 action 内捕获预算耗尽后的重 arm 仍可能走 upload-only，不能与新 action
启动混同，也不表示每次 poll 都重读校准。
历史上自 2026-09-15 的模板 v2 起，校准块随录入模板持久化。本轮 v3 保留
该校准 fallback 能力，但不兼容旧 v1/v2（见 §6 本地模板边界）；不得为提取旧
校准而绕过版本拒绝。破损读取第 2 次优先有效 v3 模板内嵌副本，否则用
previous-session 副本，经完整初始化链恢复并检查首次 warmup（§8 第 3 条）。
校准读取必须完整收到 5356 字节；传输出错或短读（含零字节）即丢弃当前缓冲，
不覆盖上一有效 fallback。完整链入口清除背景并重新预热 3 帧，含同 action 的
watchdog 恢复，避免中途重初始化绕过 adopted 块自检。

## 5. 采集循环

- 取帧：PRE_FIRST_IMAGE(25 包，仅首个循环) → `64 14 ec` 帧 → REPEAT(8 包) +
  `64 14 ec` 帧 ×N → POST_REPEAT(9 包)
- **采集结束必须发关闭序列**（topni1 POST_REPEAT，含 AGC/曝光 `71` 族）：
  防止传感器滞留连续采集模式导致按压失灵（真机两次复现）
- Windows 的帧循环同样用 REPEAT（8 包）而非 POST_CAL（20 包），见 §7

## 6. 指纹在检

- 硬件在检：轮询 `60 01`，topni1 以 `resp[5] > 0x03` 判手指——**不可靠**。
  真机实测对按压无反应（1199 次轮询恒 0x01），Windows 也不依赖它（§7）
- 软件判据（各实现对比）：
  - topni1：相邻像素差平方均值 (100, 1000) 开区间
  - championswimmer 三门框架（本驱动采用）：当前
    `calculate_finger_heuristics` 有背景时用 `ABS(val-bg)`、无背景用原值，
    仅差值/原值 `>15` 的像素参与 coverage 与 intensity；三门同判存在——
    coverage ≥18% 且 intensity ≥10 且 raw_finger_pixels ≥800
    （EGIS0575_PRESENCE_MIN_*，egis0575.h）。历史 EH575 数据集验证：
    无指帧 coverage 最高 17% vs 手指帧最低 19%（56 指/450 空帧）；仅为旧
    管线历史边界，不适用于新 signed-centered 预处理，须重测。
    帧“可用”默认另有 Stage-2 质量门（中值降噪+stretch5 后 grain<6%、
    0<minutiae<10、ridge>4000，见 egis0575.h Stage-2 注释块）；仅 v5 显式
    `EGIS0575_ENGINE_QUALITY=native` 改用 model-5 class 3 加基础防护，`shadow`
    只观测；两个试验模式默认关闭
  - python：np.std > 31.0

### 0.2.5 背景/录入与本地模板边界（有合成覆盖，安装后硬件验收未完成；非 USB 线格式）

- 图像用 `CLAMP(128+val-bg,0,255)`，无背景保持原值，padding 复制行末。
  warmup 要求**连续 3 个完整、非均匀且 `std<10` 的空闲帧**；复用既有
  PHANTOM 的 4 秒期限，未取得则干净失败并提示移开手指后重试。stuck-presence
  超过 4 秒不得以结构化帧刷新背景，继续等真实抬手/空闲基线。
- legacy/v3 的实际 C matcher 合成特征复现中，多 probe 点复用单一 gallery 特征可得
  **390 > 335**，second chance 关闭也如此；这不是完整 NBIS+USB 误接受证明，
  更未证明用户实际报告的全部根因。加固策略为聚类前**双向互为唯一最近邻**，
  两方向均拒绝并列；双方均 **11..120** 特征。录入低特征/重复候选连续拒绝的
  前三次提示重试，第四次失败，绝不强收；Stage-2 轮询失败不计入该候选预算。
- legacy/v3 的 best **335** / agree **150** / 同点拒绝 **650** 不降，但未为新管线/匹配器
  重标定。feedback 与 second chance 默认 **OFF**，分别仅精确
  `EGIS0575_VERIFY_FEEDBACK=1` / `EGIS0575_SECOND_CHANCE=1` 开启。学习须同一
  probe 对原始 `n_enrolled` 帧严格通过且自身 best **≥365（335+30）**；不以
  其他 probe 的 action 成功授权，不由回授帧自证，原始录入帧始终锚定。
- **v3 是主机本地模板版本，不是传感器 wire format**：tuple 仍为
  `(yaa(qqyay)ay)`，版本 **3** 明确标记 signed-centered 管线与新 matcher 策略，
  固定默认几何并保留内嵌校准 fallback。加载拒绝每帧特征数 <11 或 >120、重复帧
  （与特征顺序无关）、重复坐标、非法取向及图像范围外坐标。非默认
  `EGIS0575_ACTIVE_WIDTH` 仅供采集实验，enroll/verify 返回 `NOT_SUPPORTED`。
  旧 v1/v2 无预处理标记且不兼容，报 `DATA_INVALID`；
  绝不自动删除/迁移，也不读取用户原始数据。用户决定后才手动删除旧录入并
  重录；当前 `0.2.4-2` 的有限体验及此前独立 v5 检查均不覆盖 legacy/v3 安全验收。
  `0.2.5-1` 尚未系统安装，升级不要求重录已有可读模板，重录也不代表安全。
- **v5 是默认新录入路径，模板仍为独立的主机本地 engine 格式**：0.2.5 版本中，
  `EGIS0575_ENGINE` 未设置或为空时选择 v5；精确 `=0` 才选择 legacy/v3，精确
  `=1` 显式选择 v5，其他非空值告警后仍用 v5。新模板为 version 6 `(yyaay)`，第二字节
  记录 `raw`/`centered` 输入策略；历史 version 5 `(yaay)` 按 raw 兼容，legacy/v3
  也继续按自身类型验证。**降回 `0.2.3` 可能不能读取新 v6 模板**，升级不要求
  迁移、删除或重录已有可读模板。新 v5 默认使用 centered 输入和 10 个样本，
  可由 `EGIS0575_ENGINE_INPUT=raw|centered` 与
  `EGIS0575_ENGINE_SAMPLES=8..20` 覆盖。达到目标后运行已 pinned DLL 对拍的 directed
  pool/priority/merge/finalize，并保存合并 feature groups；通过 engine 提取与序列化的
  高相似候选继续入池并推进阶段。验证始终按已存模板类型分派，不由该变量切换。不自动
  转换、迁移或删除现有模板，也不在 v5 与 legacy/v3 之间自动回退。任一有效 probe 与
  gallery 帧同时达到 `votes >= 5 && score >= 660` 即成功早退，否则最多收集 6 个 probe。
  已开始的按压回合在抬指或帧回调检查到 1400ms 回合超时时收尾：有有效 probe 但无通过
  pair（含零票/低票）为 `NO_MATCH`，没有有效 probe 才为 `RETRY`；未接触的 idle verify
  继续等待。1400ms 不是整个 action 的总期限。rescue 仅以显式开关保留实时 probe 图像
  上下文，从不序列化，与既有 v5 payload 兼容。完整 WinBio `REDUNDANT_*`、总尝试状态
  和 AE/反馈持久化仍未完整移植；v5 `attempts`/`pooled` 仅是 Linux 诊断计数，不声称
  等价于 `MAX_ENROLL_TRY`/`CurrentEnrollNum`。
- 合法已存 v5/v6 gallery group 的解析下限为 **5** 条 feature records；实时 engine
  候选/probe 质量下限仍为 **11**，同一 pair 的 **660/5** 验证门不变，尺寸、通道、
  长度、坐标及取向校验仍保留。v6 合并 group 内仍是特征记录，不是实时图像。
- 0.2.5 每个 probe/gallery pair 只匹配一次，早退、最终判定和日志复用结果。
  首按就绪在背景预热完成后报告 `finger-needed`，检测到接触再报告 `finger-present`；
  retry、抬指收尾、cancel/close 的 shutdown 与接口释放有合成生命周期覆盖，
  不等于硬件传输故障已全部验收。
- 已包含的两项 Linux 实验默认关闭：`EGIS0575_ENROLL_SELECT=1` 只影响后续 v5
  新录入，不修改已有模板；`EGIS0575_ADAPTIVE_SETTLE=1` 仅用于 v5 verify，固定
  非空 `EGIS0575_FINGER_SETTLE_MS` 优先。rescue、native/shadow、AGC、feedback、
  second chance 仍默认关闭，不声称完整 Windows parity。

## 7. Windows 在线行为实证（2026-09-13，vmware-0.pcap 57 秒会话分析）

| 时间段 | 总线行为 | 对驱动的启示 |
|---|---|---|
| 0s | 初始化：校准上传（5356B OUT）+ POST_CAL 头（15 包）| 校准每会话仅一次 |
| 10s | 6 包保活（60 00/01/40 66 + 61 0c/0b/0a = POST_REPEAT 尾族）| 静默期维持 armed 状态 |
| 10–50s | **完全静默（零轮询）** | Windows 不值守传感器，只捕获 UI 会话 |
| 50–56s | 认证会话：REPEAT 轻循环全速（~500 包/秒，8+1 包/帧）| 帧循环用 REPEAT（8 包）而非 POST_CAL（20 包）|

结论：Windows 的传感器不过载是因为**占空比 <0.1%**（只在认证 UI 激活时
全速采集几秒）。fprintd 语义要求持续报手指状态 → 无法照抄"不值守"；
本驱动的适配 = 三档慢速帧轮询（verify/enroll 动作开始/手指事件后 15s 内 120ms；
活动后空闲 230ms ~7% 占空比；静默 30 秒后降 500ms ~3% 占空比）+
驱动内传感器健康看门狗
（10 分钟预防性重初始化 + weak-press 失敏检测自动重跑校准链）+ 校准块
主机侧 fallback（新 action 仍完整初始化，§4C）；硬挂死
场景用手动 `scripts/reset-sensor.sh`。

## 8. 已知陷阱（历史真机观测，新修复待验收）

1. **每次 claim 的 5356 字节大读配额**：同 topni1 报告。对策已验证：接口
   release+re-claim 后**重传校准**（POST_RESET→73 14 ec→写 5356B→ack→POST_CAL），
   20 秒 156 次回收零超时；每 claim 的本地防护预算从 6 帧放宽到 200（更激进的
   重传在 3.5 分钟内达 1865 次会导致固件挂死，见 comparison.md §7）。200 不是
   已证实的硬件读帧上限；累计计数跨 action 保留，仅成功的首次 claim 或 re-claim
   清零，action reset 不重置该预算
2. **bulk 端点 FIFO 残留会错位后续会话**：进程在半截响应处退出后，下个
   进程 PHASE_1 第一包即超时。对策：`USBDEVFS_RESET` 软复位
   （scripts/reset-sensor.sh，uaccess ACL 即可，无需 root）
3. 校准块读取有损坏案例（尾部 ≥100 相同字节，实测 0x3f；2026-09-14/15
   实测新形态：会话后读取返回**全零块** = 固件校准 RAM 失效，固件在后台
   以秒~分钟级重建（链内 97 软复位不能加速；驱动内 USB 端口复位反而使
   后续轮询数分钟不收敛，plain 等待是可靠愈合方式））——以上保留为历史
   观测。当前恢复策略（已有合成边界覆盖，独立真机恢复验收未完成）：首次破损立即重读；第 2 次
   优先有效 v3 template-embedded，否则 previous-session（`last_session_cal`）副本，
   重跑复位/轮询与寄存器相，再以副本替代 `72` 读，随后复位并上传。
   adopted 块首次 warmup 若全 0 或全 FF，拒绝该块，清除 current 与 last
   缓存并继续有上限重读，不在 warmup 无限等待；无可用副本或采用失败则
   以 1Hz 重读。相位轮询不收敛（2026-09-16 快速连续会话簇后曾出现）
   同样进入重试链，恢复上限仍为 7 次；每次读取记录头/尾字节，作为区分
   "FIFO 残留的帧数据"与"固件侧无效块"的线索，而非单独定因证据。
4. 无校准 → 全零帧（§4B）；`73 14 ec` 裸发二次挂死传输
5. `63 01 02 0f 03` 响应 9 字节（§2）
6. **长连续轮询渐进失敏**：>10 分钟级连续轮询使按压 coverage 从 50% 衰减
   到 2–5%——驱动内看门狗已实现自动恢复（10 分钟预防性重初始化 +
   weak-press 检测触发校准链重跑）；硬挂死场景用 `USBDEVFS_RESET` 手动恢复
7. **USB runtime autosuspend 可使固件死透（枚举级，驱动不可恢复）**：
   2026-10-11 事故——设备闲置约 1.5 小时后唤醒失败：14:38:14 libusb
   open 即 EIO，同一秒内核记录 USB disconnect，随后枚举全部 -110 超时、
   端口 power cycle 无效、热重启无效（USB 供电不断），唯彻底冷启动
   （关机+拔电源+长按放电）恢复；枚举错误风暴还拖死了同 xHCI 控制器上的
   罗技接收器。根因推断（与全部观测一致，未直接取证固件内部）：EH575
   固件的挂起/唤醒路径脆弱。挂起的三个开启源均已确认并封堵
   （2026-10-12，四层防护）：① 本包 hwdb `usb:v1C7Ap0575*
   ID_AUTOSUSPEND=1`（已从 `fprint-list-udev-hwdb.c` denylist 移除，
   v0.2.3-3 起）② systemd ≥262 自带指纹 hwdb 同条目（/etc/udev/hwdb.d/
   99-egis-no-autosuspend.hwdb 覆盖为 0）③ TLP `USB_AUTOSUSPEND=1` 默认
   （/etc/tlp.d/99-egis-fprint.conf 加 USB_DENYLIST，TLP 会主动写
   power/control=on）④ 兜底 /etc/udev/rules.d/90-egis-no-suspend.rules。
   代价：传感器常通电（功耗可忽略），换固件安全。**驱动侧教训**：此类
   故障发生在 libusb open 之前（枚举层），驱动内探活逻辑无从介入——
   正确修法在电源管理层，不在协议层

## 9. 历史系统集成观测（2026-09-13 00:39，非当前安全验收）

传感器健康态下 fprintd 全链路曾记录：`probes=1 best_score=1086/300 => MATCH`
（修复前引擎 + 旧阈值 300——本轮保留 335，未按新策略重标定；见
windows-engine-tables §7），coverage 51%，早退约 2s。此记录仅说明当时
早退、多 probe 收集与双帧一致路径走通，不验证新预处理/匹配器或 FAR。
历史本地版本 `0.2.2-1.1` 已有异指 `verify-match` 报告且不安全，确切根因未定案；
此前独立检查时测试主机安装 `0.2.2-10`、`0.2.3` 尚未系统安装，系统库与 PAM
未改动；这些是历史快照。独立 `build-check` + 新 v5 模板的有限正负检查也仅适用于
当时构建。当前用户安装的是 `0.2.4-2`，反馈体验不错，但日志没有逐次身份标签；
本次 0.2.5-1 尚无系统安装后的独立硬件/安全验收。以上均不构成 FAR/FRR、Windows
parity 或 legacy/v3 验收，见 [Local hardware checks](windows-engine-pipeline.md#8-local-hardware-checks)。

## 10. 尚未逆向的部分

2026-09-13 起，原三项未知全部解决（详见 §2 命令表与 §4C）：
`73 14 ec` = 通用块写头（长度参数化）；校准持久化 = 主机侧缓存 +
每会话 73 上传（无传感器烧写）；`71 …` = 检测模式参数块（含动态强度值），
`97 00 00` = 复位（ack 状态位须为 1）。

当前开放项：
- `80`/`81`/`90`/`98`/`99 xx` 命令族存在于 v3.7.1.1 DLL 但从未在
  2021 pcap 上线——语义已从反编译推断（§2），真机行为未观测
- 寄存器地址映射（0x2d/0x35/0x40/0x50/0x67/0x0a/0x0b/0x0c …）仍为
  黑盒：只知行为不知硬件含义，需 CET300 数据手册（未公开）
- 校准块 5356 字节的内部布局（Zone1/Zone2 坏点表 + VDM 均值参数，
  DLL 字符串推断）——对我们按透明 blob 处理已够用

（中断端点 0x83/0x84 的疑问已由 §7 解答：Windows 未使用；DLL 存在
EGIS_WAIT_INTERRUPT/EGIS_TZ_STATE_NOTIFY_FINGER_DOWN 字符串，推测为
非 USB 版本/未启用的固件能力。）

## 参考实现索引

| 实现 | 路径 | 备注 |
|---|---|---|
| topni1 (EH575) | `refs/topni1-libfprint/libfprint/drivers/egis0575.{c,h}` | 校准流程完整，swipe 模型 |
| championswimmer (EH577 权威最新 b19955e) | `refs/libfprint-eh577/refs/libfprint/libfprint/drivers/egis0577.{c,h}` | press 架构基座，70×52 |
| Animeshz 原始补丁 (2021) | `refs/EgisTec-EH575/libfprint.patch` | pcap + Ghidra 在同仓库 `findings/` |
| python 独立实现 | `refs/python-egistec-eh575/open-fprintd-eh575/egis_driver/egis_driver.py` | 交叉验证序列等价性 |

参考库不随本仓库分发（见根 README），可按上表路径自行获取。
