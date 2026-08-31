# STM32H743XIH6 项目开发与接手人注意事项

> **READ THIS FIRST / 接手项目先完整阅读本文。**
> **称呼统一：** 本文所有面向后续接手主体的说明统一使用“接手人”或“接手人注意事项”；不再按接手主体身份区分称呼。
> 本文是当前精简交接包中**唯一的 Markdown，也是最高级开发合同、恢复手册、性能基线和接手人注意事项入口**。
> 目标是让后续接手人在不了解历史讨论的情况下，也能安全继续开发；不要另建第二份“临时说明”与本文形成双重事实源。
> 如果本文、旧注释、CubeMX 自动生成内容三者出现冲突：**外设启用、固定引脚、GPIO AF、外设 kernel/初始化参数首先以当前权威 `.ioc` 为唯一配置真源**；人工 BSP 只能消费生成结果。性能/生命周期行为再以当前人工维护源码 + Keil 实际构建 + 真机结果闭环，并同步修正文档；不要凭经验擅自“修正”已经实测稳定的硬件参数。
>
> **底层性能与生命周期长测基线：Stage-20 LVGL Production Lifecycle Hardening R2；当前正式板级发布基线：R8。** Stage-19 FTH4 + 15 ms、Stage-20 `release 30/35/60`、normal `scene 8`、Hardening R1 `release 15` 均已真机闭环；R2 又在 normal `lvgl` 6 s 自动场景轮播下持续运行远超原约 3 分钟复现窗口，`sceneLife bulk=121`、`tree/fallback=0/0`、`health=0`，heap/Direct/Ultra/SPI/DMA2D/HAL/LCD error 均正常，原 TLSF `block_is_free(block)` 卡死未再出现。R8 在继承这条长测性能/生命周期链的基础上完成后续 correctness、zero-config、Camera 与中文手册化，并已由项目所有者确认最终 Rebuild/LVGL/Camera/UART 真机门禁全部通过。
> **当前已签字正式基线：Production Board-Qualified Final R8；当前开发候选：R9 Long-Run Recovery + W25Q64 Assets Source Candidate。** R8 已完成 ArmClang V6.24 Rebuild 与项目所有者的最终真机门禁，LVGL normal scene 8、Camera 进出页/`cam test`、UART smoke 均通过，因此 R8 现在是本项目正式的板级发布基线。R8 继承 R7 的全部 correctness 修复、R2 已验证生命周期基线和 R6 zero-config 集成，不增加新的 LVGL 性能 fast path。普通业务页面原则上只 `#include "lvgl.h"`；接手人只需 `LCD_Init() -> LVGL_Port_Init()`，之后主循环持续 `LVGL_Port_Service()`，即可自动获得通用 Production 优化。R8 的人工维护源码已经补成**手册级中文注释**：模块架构、所有权、状态机、函数参数/返回值、结构体字段、模块状态变量、关键局部变量、单位、生命周期、中断上下文、失败恢复和禁止事项均在源码旁解释。R8 签字时 `main.c` 保持 R7 字节级不变；R9 起按项目所有者最新要求，人工业务逻辑仍尽量不碰 `main.c`，但 `.ioc` 作为外设/引脚唯一真源，CubeMX 正常生成或重排的 `main.c`/外设初始化代码不受该历史限制。当前精简交接包本身没有 `fmc.h`。`fmc.c` 中 CubeMX 机器识别的 `USER CODE BEGIN/END` 标记和 ST 官方版权/许可原文必须保持原文，除此之外的人工解释性注释统一使用中文；LVGL、DMA2D、寄存器位、API/变量/枚举真实名字等技术标识保留原拼写，以保证可搜索和与代码一一对应。
> **R8 相对 R7 只有一处有意的执行逻辑变化：Camera 双槽 DMA 获取后验证新增硬件环形写游标。** STM32H7 DCMI 双缓冲路径中，DMA 完成时硬件会先切换 M0/M1 目标，真正的 DCMI 帧回调可能稍后才更新软件 `sequence/state`；旧 `FrameIsValid()` 只看当前写槽+软件序号，在“DMA 已经完整覆盖借用槽并切走，但帧 IRQ 尚未发布新序号”的极窄窗口可能误把旧帧判有效。R8 在 TryAcquire 时记录 CT+NDTR 统一双帧环游标，复制完成后再次采样并比较前向路径；只要 DMA 自获取后曾进入借用槽就保守判失效。除 `BSP/Camera/dcmi_ov2640.c` 外，其余 26 个 C/H 文件去除注释后的执行 token 与 R7 完全一致，`main.c` 字节级一致。**R8 的 ArmClang V6.24 Rebuild、LVGL、Camera、UART 最终真机门禁已经由项目所有者确认通过，因此该版本现已正式签字为 `Production Board-Qualified Final R8`。**
> 历史 R3～R7 分别聚焦接手体验、safe-path、zero-config 与最终发布审计。本文后面的 Stage-1～19 章节仍是实验历史；凡旧章节与本段或最新 Stage-20/R7/R8/R9 章节冲突，以**当前人工源码 + 最新 R9 章节 + Keil/真机结果**为准；但在 R9 完成新门禁前，发生回归时仍应以 R8 Board-Qualified 包作为回退对照。R9 没有改变 SPI/FTH4/DMA2D/LVGL 性能主链，不要求重跑 30/60/120 s 性能 benchmark；需要新增的是 W25Q64 首刷/CRC 和数小时长稳/IWDG 守护门禁。



---

## R9-LVHEAP-DIAG5：LVGL 最终静态审计与上板候选（2026-08-31）

> **身份：DIAG4 接手人注意事项版之后的 LVGL 最终静态审计候选。** 本轮不新增 LVGL fast path、不修改 W25Q64/QSPI、MPU、SDRAM、LCD/SPI5、Camera、字体/资源 ABI，也不修改 IWDG 执行逻辑；只对现有 LVGL 运行链做最后一次源码/链接合同复核，并把结论固化到本文。执行源码与 DIAG4 保持一致。

### 最终检查结论

本轮逐项复核 `App/LVGL/lvgl_port.c`、`lvgl_demo.c`、`app_lvgl.c`、`lvgl_benchmark.c`、FaultDiag、scatter 与 Keil Pack 引用后，**没有发现需要继续修改执行代码的新确定性缺陷**。当前候选保留以下关键安全链：

- LVGL 固定使用 Pack **9.5.0**；本候选不擅自升级第三方 Pack，避免 private ABI、DMA2D draw-unit、动画与 benchmark 基线同时漂移；
- `work_mem_int` 固定在 `0xC0000000` 起始的 WT SDRAM，两个 LVGL full-frame draw buffer 从 `0xC0020000` 起始，链接布局不重叠；
- 4 MiB extra heap 继续按当前 `LV_MEM_SIZE + LV_MEM_POOL_EXPAND_SIZE` 限制切成多个合法 TLSF pool，并在 pool 间保留 32-byte red-zone；不得改回一个超大单 pool；
- normal/manual 场景切换按 `ENTRY -> ANIM_TEARDOWN -> OBJ_CLEAN -> SCENE_BUILD` 四阶段执行 allocator 深检；benchmark/fast-churn 不插入深检，保持历史性能语义；
- 旧对象树必须先解除动画并用公开 API 验证没有 live animation，只有后置条件成立才允许 `lv_obj_clean(s_root)`；证明失败时冻结旧树并停止自动轮播，禁止“带病 clean”；
- Page SDK 的关闭请求在 timer/event callback 内只锁存，真正 `lv_timer_delete()` / `lv_obj_delete()` 统一回到 `AppLVGL_InternalServiceAtSafePoint()`；Page root 的 DELETE observer 常驻到对象销毁，不再为每次 teardown 反复 add/remove event descriptor；
- Demo/Page root 新增 event descriptor 均做 `event_count + tail descriptor identity` 发布后置验证，用于覆盖 LVGL 9.5.0 `lv_event_add()` 底层 array push 失败不完整传播的边界；
- 长稳 runtime guard 只低频检查固定 pool red-zone，不周期调用 `lv_mem_test()`；深度 TLSF 遍历只保留在初始化/人工诊断/本轮 scene boundary 取证路径，避免“诊断器继续遍历已损坏链表”；
- scene boundary 深检前发布 `CTX=0x48454150 ('HEAP') / CTX0=from<<16|to / CTX1=phase` breadcrumb；即使 `lv_mem_test()` 自己在坏链表上 Fault，也能从 Fault UART 得到最后生命周期阶段；
- `lv_timer_handler()` 的高频入口仍只有 Port owner；App 页面不得绕过 Port 直接推进 timer handler，也不得在 ISR/DMA callback 里调用 LVGL；
- WB SDRAM atlas 在作为 DMA2D immutable source 前继续通过 `LVGL_Port_RegisterImmutableDma2dSource()` 完成一次 CPU->DMA cache ownership 交接；
- LVGL full-frame RGB565 draw buffer、DMA2D/ST7789 wire bridge、Direct/Ultra 专用路径的 owner/退化逻辑保持原签字基线，不因本轮诊断再做性能结构修改。

### 本轮明确没有继续“修”的内容

当前现场已经证明后续 BusFault 可落在 `lv_tlsf_malloc()`，但**仍未通过一次新的真机日志证明第一次破坏 TLSF 的具体 API**。因此本轮不允许为了追求“代码看起来更安全”而：

- 修改 Pack 内 `lv_tlsf.c/lv_mem.c`；
- 猜测并删除 Motion Cards/style/event/animation 功能；
- 调整 `LV_MEM_SIZE`、pool chunk 数量或 SDRAM/MPU 分区；
- 把 W25Q64 从 indirect QSPI 改成 memory-mapped；
- 关闭 DMA2D/Direct/Ultra 作为永久修复；
- 在每次 malloc/free 热路径插入 UART、HAL 或高频全堆扫描。

第三方 LVGL 9.5.0 在正式发布后仍有上游 OOM/对象创建失败处理等修复继续合入，因此**本候选只声称“当前项目人工 owner/lifecycle/diagnostic 链已完成静态复核”，不声称 Pack 9.5.0 本身无缺陷**。若后续决定升级 LVGL，必须作为独立版本迁移重新验证 private ABI、DMA2D、event、animation、TLSF pool、benchmark 与 normal carousel，不能把升级混入当前根因实验。

### 最终上板门禁

本候选 Rebuild All 后，第一次只执行：

```text
lvgl
```

保持 `pageAuto=OFF / demoSceneAuto=1`，不要先运行 benchmark/profile/camera。必须保存本次构建对应的 `.axf + .map`。

出现异常时优先保留完整：

```text
[GUARD] ... CTX/CTX0/CTX1 ...
[FAULT] ... CTX/CTX0/CTX1 ...
```

phase 判读固定为：

```text
1 = ENTRY
2 = ANIM_TEARDOWN
3 = OBJ_CLEAN
4 = SCENE_BUILD
```

若数小时/过夜 normal carousel 不再出现 Fault/Guard，再继续 Scene 8、benchmark/profile、Camera/UART 等历史回归。**在新真机证据出现前，本包作为 LVGL 最终诊断候选，不替代 R8 Board-Qualified 正式回退基线。**

---

## R9-LVHEAP-DIAG3：IWDG1 零物理 GPIO 占用审计版（2026-08-31）

> **本节优先于 DIAG2 的 IWDG pin/clock 解释；执行逻辑不改变 DIAG2。** 本轮针对项目所有者“看门狗不得占用 GPIO”的要求做完整 `.ioc`/源码/Keil 静态复核。

STM32H743XIH 的 IWDG1 使用芯片内部专用 LSI 低速时钟，不需要也不允许为看门狗分配外部 GPIO。CubeMX 为 IWDG1 显示的 `VP_IWDG1_VS_IWDG` 是 **Virtual Pin / 虚拟激活节点**，不是 PA/PB/.../PK 物理引脚，也不会改变 `MX_GPIO_Init()` 的真实 GPIO 配置。该 VP 必须保留，用来让 `.ioc` 记录 IWDG1 已启用；**不得为了“释放 GPIO”删除这个 VP**。

本轮把原 R9 `.ioc` 与 DIAG2 `.ioc` 做逐行/集合对比，结果：

```text
原 R9:   real pins = 72, virtual pins = 3
DIAG3:   real pins = 72, virtual pins = 4
新增 VP: VP_IWDG1_VS_IWDG only
真实 GPIO 集合变化: 0
```

`.ioc` 相对原 R9 只有 IWDG1 本身的参数/IP/虚拟激活节点、IP/pin 计数以及 `MX_IWDG1_Init` 的函数列表项发生变化；PF6/PF7/PF8/PF9/PF10/PG6 等 QSPI pin、LCD SPI5 pin、Camera DCMI/SCCB pin、UART1 pin、FMC SDRAM pin、SWD pin 全部保持原 R9。

IWDG1 固定配置仍由 `.ioc` 唯一维护：

```text
Prescaler = IWDG_PRESCALER_256
Reload    = 999
Window    = 4095
clock     = internal dedicated LSI (nominal 32 kHz)
nominal timeout ~= (999 + 1) * 256 / 32000 = 8.0 s
physical GPIO = 0
```

`Window=4095` 大于当前 reload 范围，运行期刷新不形成额外的早喂窗口限制；实际 timeout 会随 LSI RC 误差变化，因此 `8 s` 是名义值而不是精密定时保证。

本轮源码/工程审计还确认：

- App/BSP/Diagnostics 中不存在 `IWDG1->KR/PR/RLR/WINR = ...` 人工初始化写；
- `FaultDiag_WatchdogStart()` 只调用 CubeMX 生成的 `MX_IWDG1_Init()`，之后只用 `HAL_IWDG_Refresh(&hiwdg1)`；
- `main()` 普通外设初始化序列不自动调用 `MX_IWDG1_Init()`，IWDG 仍在 W25 factory/冷资源/Camera 慢初始化完成后才启动；
- `App_Run()` 只有完整 super-loop + runtime guard 健康时才刷新；ISR/LCD/DMA service 不分散喂狗；
- Keil 工程引用 CubeMX 生成的 `Core/Src/iwdg.c` 和 HAL `stm32h7xx_hal_iwdg.c`；
- `.ioc` 中不存在任何 `PAx/PBx/.../PKx.Signal=IWDG...` 或 `GPIO_Label=IWDG...` 物理 pin 绑定。

CubeMX Generate Code 后必须人工确认一次：Pinout 中 IWDG1 只显示虚拟 `VP_IWDG1_VS_IWDG`，没有任何真实 MCU ball 被 IWDG 占用；生成 `iwdg.c/iwdg.h` 后再 Rebuild All。

## R9-LVHEAP-DIAG2：IWDG1 `.ioc` 单一配置源修正（2026-08-31）

> **本节优先于 DIAG1 中所有旧 watchdog 实现描述。** LVGL/TLSF 四阶段 breadcrumb/深检逻辑不变；本轮只纠正 IWDG owner。

项目所有者再次明确：**IWDG1 与 QSPI/SPI/FMC/DMA2D 一样属于 CubeMX 管理外设，固定初始化参数不得在人工 BSP/Diagnostics 中手写。**
上一版 DIAG1 的 `fault_diag.c` 直接写 `IWDG1->KR/PR/RLR`，虽然运行意图是晚启动 8s watchdog，但形成了 `.ioc` 之外的第二套硬件配置源，违反本文长期合同；DIAG2 已删除该实现。

当前唯一配置链为：

```text
STM32H743XIH_fixed.ioc
  IWDG1 enabled
  Prescaler = IWDG_PRESCALER_256
  Reload    = 999
  Window    = 4095
  main auto-call = disabled
        ↓ CubeMX Generate Code
Core/Src/iwdg.c + Core/Inc/iwdg.h
  MX_IWDG1_Init() / hiwdg1
        ↓ App_Init() 慢启动全部完成
FaultDiag_WatchdogStart()
  MX_IWDG1_Init()
        ↓ runtime only
HAL_IWDG_Refresh(&hiwdg1)
```

“main auto-call disabled”是**启动时机策略**而不是第二套外设参数：IWDG 一旦 `HAL_IWDG_Init()` 就不可软件关闭，而 R9 的 W25 factory/完整资源 CRC/冷 atlas/font preload 都刻意位于 watchdog 启动前。
因此 `.ioc` 仍负责实例、HAL module 和全部固定参数，同时禁止 CubeMX 在 `main()` 的普通外设初始化序列中自动启动 IWDG；运行期 owner `FaultDiag` 只调用 CubeMX 生成入口，不再写 IWDG 配置寄存器。

CubeMX Generate 后必须确认：

- 生成 `Core/Src/iwdg.c`、`Core/Inc/iwdg.h`，handle 为 `hiwdg1`，入口为 `MX_IWDG1_Init()`；
- 生成配置为 `IWDG_PRESCALER_256 / Reload=999 / Window=4095`；
- `main()` **不自动调用** `MX_IWDG1_Init()`；唯一启动点仍是 `App_Init()` 尾部 `FaultDiag_WatchdogStart()`；
- HAL 配置启用 IWDG module，Keil 工程包含 `stm32h7xx_hal_iwdg.c`；
- 人工 App/BSP/Diagnostics 中不得再出现 `IWDG1->KR/PR/RLR/WINR = ...` 的初始化写。

## R9-LVHEAP-DIAG1：LVGL/TLSF 首次损坏定位完整候选（2026-08-31）

> **身份：只用于当前 LVGL 长稳根因定位的诊断候选，不替代 R8 正式签字基线，也不等同于 R9 Production 签字。**
> 本候选基于原 `R9 Long-Run Recovery + W25Q64 Assets Source Candidate`，只增加 LVGL 场景生命周期深检和 Fault-safe breadcrumb；
> **不修改 W25Q64/QSPI、MPU、SDRAM 分区、LCD/SPI5、Camera、DMA2D、字体/资源 ABI。**

### 为什么要做这一版

最新真机 normal `lvgl` 自动场景轮播再次出现 BusFault，匹配该次构建的 `.map/.axf` 后，
`PC=0x08097898` 位于 `lv_tlsf_malloc()`；有效地址解码也与 BFAR 完全闭合。当前证据证明的是：
**TLSF 在后续 malloc 暴露问题时已经不可信**，但尚不能仅靠最终崩溃点证明“第一次破坏”发生在 malloc、Motion Cards、W25Q64 或某个特定对象。

当前又已确认：

- LVGL 内建 128 KiB `work_mem_int` 从 `0xC0000000` 开始，两个 LVGL render buffer 从 `0xC0020000` 开始，静态链接地址不重叠；
- W25Q64 当前使用 indirect QSPI，工程没有把 W25 offset 当 CPU memory-mapped 指针解引用的主路径；
- Camera/UART/SPI/DCMI ISR 没有直接调用 LVGL API；
- 旧 R2 已经修过“动画仍引用旧对象树却执行 `lv_obj_clean()`”的确定性生命周期漏洞，R9 当前仍保留 detach + post-verify，
  因此这次必须抓到**新的第一个 allocator invariant 失效阶段**，不能简单复用旧结论。

### 本候选只改 3 个执行源码文件

```text
App/LVGL/lvgl_demo.c
BSP/Diagnostics/fault_diag.c
BSP/Diagnostics/fault_diag.h
```

`lvgl_demo.c` 在非 benchmark/非 fast-churn 的场景切换加入四个受控深检阶段：

```text
phase=1 ENTRY           ：碰旧树 owner/animation 前
phase=2 ANIM_TEARDOWN   ：旧树 animation detach + post-verify 后
phase=3 OBJ_CLEAN       ：lv_obj_clean(s_root) 返回后的第一时间
phase=4 SCENE_BUILD     ：新场景对象/style/event/animation 建立完成后
```

每个阶段使用现有 `LVGL_Port_TestAllocatorIntegrity()`，即固定 pool red-zone + `lv_mem_test()`。
这不是常驻产品热路径：`lv_mem_test()` 会遍历 TLSF 链表，故本候选只用于 normal/manual LVGL 根因定位；benchmark/fast-churn 自动跳过，避免污染历史性能合同。

为解决“堆已经严重损坏时，`lv_mem_test()` 自己可能在返回 FAIL 前 BusFault”的问题，FaultDiag 新增三个无堆/无 UART breadcrumb 字段：

```text
CTX  = 0x48454150   // ASCII 'HEAP'
CTX0 = from_scene << 16 | to_scene
CTX1 = phase
```

- 若阶段操作或 `lv_mem_test()` 内直接 Fault，普通 `[FAULT]` 会打印 CTX/CTX0/CTX1；
- 若深检正常返回 FAIL，Demo 立即调用 `FaultDiag_GuardPanic()`，`[GUARD]` 同样打印 CTX/CTX0/CTX1，并停止喂 IWDG；
- 完整新场景 build + 深检成功后立即清 breadcrumb，避免后续无关 Fault 携带陈旧场景上下文。

### 真机门禁只跑这一条

烧录本候选后先只执行：

```text
lvgl
```

保持 `pageAuto=OFF`、`demoSceneAuto=1`；暂时不要运行 benchmark/profile/camera/其它压力测试。

判读规则：

```text
phase=1 失败 -> 前一场景运行期已经损坏 heap
phase=2 失败 -> animation teardown/delete/verify 阶段
phase=3 失败 -> lv_obj_clean() / object-event-style-child-array free/coalesce 阶段
phase=4 失败 -> 新场景 build 的 object/style/event/animation 分配/扩容阶段
```

出现 `[FAULT]` 或 `[GUARD]` 后，必须保留整段 UART 日志以及**与该次烧录完全匹配的 `.axf + .map`**；
下一轮只在首次失败 phase 内继续二分，不再修改 W25Q64、MPU、SDRAM/LCD 等已经降级的方向。

---

## R9 接手人注意事项——SDK 交接摘要（2026-08-30，先读这一节即可开始普通业务开发）

> **当前身份：R9 SDK Source Candidate。** 本轮已经把此前 R9 长稳修复、LVGL Production Port 与 W25Q64/HAS2 资源链进一步包装成接手人可直接使用的薄 SDK；**R8 仍是最近一次已签字的 Production Board-Qualified 回退基线**。本节作为接手人注意事项的快速入口；详细合同仍以本文 R9.1~R9.5、当前 `.ioc`、当前人工源码和真机结果为准。

### 交接 1：这轮到底新增了什么

新增/正式接入的接手接口主要有三组：

```text
普通 LVGL 页面：
  App/LVGL/app_lvgl.h
  App/LVGL/app_lvgl.c
  App/LVGL/app_lvgl_internal.h   // 仅 App 总控使用，普通页面不要 include

普通板载资源：
  App/app_assets.h
  App/app_assets.c

普通 LVGL 字体：
  App/LVGL/app_fonts.h
  App/LVGL/app_fonts.c
  # W25Q64/HAS2 AFN1 冷资源 -> WB SDRAM hot cache -> 标准 lv_font_t

底层仍沿用：
  App/LVGL/lvgl_port.*           // Production LVGL 性能/显示所有权
  BSP/Storage/board_assets.*     // HAS2/catalog/Factory owner
  BSP/Storage/w25q64.*           // W25Q64 1-1-1 SDR/40MHz 底层驱动
```

这轮**没有改变**已经验证的 480/240 MHz、FMC/SDRAM、SPI5 80 Mbit/s、FTH4、15 ms、WT/WB/NC SDRAM、LCD async pipeline、Camera R8 CT+NDTR 或 Scene 8 Direct/Ultra 专项合同。目标是让接手人更少碰这些底层细节，而不是再造第二套渲染器/存储栈。

### 交接 2：普通 LVGL 页面 5 分钟上手

普通页面仍然直接写标准 LVGL widget/style/event API，只把**页面 owner、timer、普通对象动画**交给 `AppLVGL`：

```c
#include "app_lvgl.h"

static AppLVGL_PageHandle s_page = APP_LVGL_PAGE_INVALID;

static void Page_Tick(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer, void *user)
{
    (void)page;
    (void)timer;
    (void)user;
    /* 只更新业务/控件；不要在这里调用 lv_timer_handler()。 */
}

static uint8_t Page_Build(AppLVGL_PageHandle page, lv_obj_t *root, void *user)
{
    (void)user;

    lv_obj_t *label = lv_label_create(root);
    lv_label_set_text(label, "Hello H743");

    if (AppLVGL_TimerCreate(page, Page_Tick, 100U, NULL) == APP_LVGL_TIMER_INVALID) {
        return 0U;
    }

    return 1U;
}

void Page_Open(void)
{
    if (s_page == APP_LVGL_PAGE_INVALID) {
        s_page = APP_LVGL_PAGE_CREATE("page", Page_Build);
    }
}

void Page_Close(void)
{
    (void)AppLVGL_PageCloseRef(&s_page);
}
```

接手人因此自动继承当前 Production Port 的 FULL RGB565 双 render buffer、WT SDRAM、原生 DMA2D、invalidate batching、deadline gating、15 ms cadence、LCD one-deep wire pipeline 与 SPI5 DMA；**不要为了“享受优化”再手动打开 Scene 8 Direct/Ultra**。Direct/Ultra 仍然只属于严格合同成立时的内部专项 fast-path。

必须记住的 LVGL 边界只有几条：

- SDK 页面不要混用 raw `lv_timer_create/delete()` 与 `AppLVGL` page owner；
- 普通对象动画优先 `AppLVGL_AnimStartObject/Simple()`；需要高级 lifecycle/custom callback 时单独设计 owner，不要伪装成自动 owner；
- 页面关闭只调用 `AppLVGL_PageClose*()`，不要直接 `lv_obj_delete(root)`；若 page 挂在自定义 parent/screen 下，必须先 Close 页面再删除 parent/切换并销毁旧 screen，否则会被记为 lifecycle violation；
- `AppLVGL_InternalServiceAtSafePoint()` 是 App 私有安全点，不属于页面 API；
- ISR 中仍然禁止直接调用 LVGL。

### 交接 3：W25Q64/资源开发 5 分钟上手

资源接手人**不要手算 W25Q64 offset，也不要在页面里自己决定资源 size/SDRAM 地址**。新增生产资源时只改 `BOARD_ASSETS_CATALOG(X)`，然后在使用模块中按 symbol 声明 hot cache：

```c
#include "app_assets.h"

/* MY_LOGO 必须来自 BOARD_ASSETS_CATALOG(X)。size 自动来自 catalog，storage 自动进入 WB SDRAM。 */
APP_ASSET_CACHE_DEFINE(g_logo_cache, MY_LOGO);

static uint8_t Page_Build(AppLVGL_PageHandle page, lv_obj_t *root, void *user)
{
    AppAssetView logo;
    (void)page;
    (void)root;
    (void)user;

    if (AppAssets_EnsureView(&g_logo_cache, &logo) != BOARD_ASSETS_OK) {
        return 0U;
    }

    /* logo.data / logo.size / logo.format 已经是 CRC 验证后的 RAM/SDRAM hot view。
       页面后续热路径不要再读 W25Q64。 */
    return 1U;
}
```

`AppAssets_EnsureView()` 可以在每次 page enter/build 无条件调用：cache 当前有效时只做 O(1) RAM identity 检查，不会重复读 W25Q64；首次加载、主动 invalidate 或 package reload 后才会真正从冷存储读取并做 CRC。

如果需要跨帧长期保存 `AppAssetView`，使用前调用 `AppAssets_IsViewCurrent()`；更简单、更推荐的做法是需要时重新 `EnsureView()`。`AppAssetView` 是借用视图，来源 `AppAssetCache`/storage 建议始终使用全局或静态生命周期。

LVGL UI 字体已经按同一规则包装成 `AppFonts`。当前 `UI14/UI18/UI24` 三套 AFN1 字体是 required HAS2 资源；启动时一次性 CRC 加载到 WB SDRAM，页面拿到的是标准 `lv_font_t`，glyph 热路径不访问 QSPI：

```c
#include "app_fonts.h"

lv_obj_t *label = lv_label_create(root);
lv_label_set_text(label, "Hello H743");
const lv_font_t *font = AppFonts_Get(APP_FONT_UI_18);
if (font != NULL) lv_obj_set_style_text_font(label, font, 0);
```

不要把 `lv_font_t` 本体序列化到 W25Q64：它含运行时 callback/descriptor 指针。W25 中保存的是无指针 AFN1 元数据 + A8 glyph bitmap，`AppFonts` 在 RAM 中重建 `lv_font_t`。当前字形集合覆盖 ASCII `0x20..0x7E`、`U+00B0` 与 `U+2022`；中文/图标字体后续沿同一 AFN1/catalog 机制增加独立资源，不应偷偷扩大现有 ABI。

**接手人注意事项——底层 bring-up/维修：**

```text
优先安全写：BSP_W25Q64_ProgramChecked()
优先安全擦：BSP_W25Q64_EraseRangeChecked()
诊断：      BSP_W25Q64_ReadStatusRegisters() / BSP_W25Q64_GetStats()
恢复：      BSP_W25Q64_Recover()
```

raw `Write/Erase*` 仍保留给 Factory/expert，但不是普通业务默认入口。驱动不会偷偷清 BP/CMP/WPS/QE，也不会发送 individual unlock；写保护状态不符合预期时明确返回 `PROTECTED`。公开阻塞 QSPI API 有原子 owner，重入返回 `BUSY`；ISR、DMA callback 或 `PRIMASK/BASEPRI/FAULTMASK` critical context 会在碰 HAL 前返回 `CONTEXT`。

### 交接 4：这轮已经专门修过哪些“SDK 自己的隐藏 bug”

不要把“包装层更方便”理解成“只加了语法糖”。本轮已经专门对新 SDK 做了第二轮反向审计，并实际修过：

- PageContext 固定槽复用造成的 stale-pointer/ABA → 页面公开改成 `slot+generation` 值句柄；
- timer 裸指针复用 → generation-safe timer handle；
- page/timer generation 理论回绕 → 永不回绕，耗尽后明确拒绝新 owner；
- build/event/timer callback 内 close 可能在当前调用栈释放对象 → 统一 deferred close，只在 App 安全点 teardown；
- 页面如果能调用 Service 可能把 deferred close 又拉回 callback 栈 → Service 移入 internal header；
- animation template 浅拷贝可能继承危险 lifecycle callback/内部状态 → 从干净 `lv_anim_init()` 白名单重建；
- package reload 失败后旧 cache 仍可能被当成 current → reload 开始即推进 package generation；
- cache 读取到一半失败、buffer 被部分覆盖时旧 view 仍可能 current → cache-local epoch 在 Prepare 开始即推进；
- package/cache identity 理论回绕 → 均采用不回绕策略；
- generation 已耗尽却先进行 Factory 擦写 → 现在任何 QSPI 修改前先拒绝；
- 页面重复进入总调用 Prepare 导致重复 MiB 级 QSPI 读取 → `EnsureCache/EnsureView` 热时 O(1) 返回；
- W25Q64 公开 API 并发进入 → 原子 owner + `BUSY`；
- ISR/临界区进入阻塞 HAL QSPI → `CONTEXT` 硬拒绝；
- W25Q64 不同代器件 SR3/WPS ABI 差异 → `AUTO/FORCE_OFF/FORCE_ON` 明确策略，不能盲解；
- AppLVGL 对象 owner 判定沿损坏/循环 parent 链可能永久循环 → parent walk 增加固定深度上限并 fail closed；
- Demo 即使 bulk `lv_anim_delete_all()` 返回 0 remaining，仍缺少“旧树逐节点已无动画引用”的独立后置验证 → 现在 bulk 后仍递归验证，深度异常时阻止 `lv_obj_clean()`；
- `LVGL_Port_Init()` 在 `lv_init()` 后 Production 门禁失败会保留 sticky half-init，旧 Service 仅看核心初始化位可能继续推进 timer → Service/active owner 现在只接受 `LVGL_PORT_INIT_OK`；
- LVGL DMA2D fast-path 的 `width*pixel_bytes`、坐标差、负 `INT32_MIN` 裁剪、二维 offset/footprint、pointer base+offset、stride/pixel 对齐存在 malformed 输入下回绕/UB/截断风险 → 统一 checked arithmetic + layer 范围证明 + fail closed；
- LVGL 9.5 `lv_draw_buf_width_to_stride()` 使用/返回 `uint32_t`，内部先做 `width*bpp`；损坏的超大 layer width 可能在官方 helper 内先发生 32 位无符号回绕，旧代码部分位置又把返回值先存入 `int32_t` → 现在统一由 checked-stride helper 先用 64 位证明 `width*bpp+7` 可表示，再调用官方 helper并验证最终 stride 不小于最小行字节；所有 fast-path 不再裸调用该 helper；
- STM32H743 DMA2D 的 NLR `PL/NL` 与 OOR/FGOR/BGOR line-offset 都是有限位宽字段；malformed 的超宽/超高矩形或超大 stride 即使内存范围本身未溢出，也可能在寄存器写入时被静默截断 → 所有本项目自定义 DMA2D fast-path/batch 现在先验证 `PL<=0x3FFF`、`NL<=0xFFFF`、line-offset<=`0x3FFF` 且 stride 为整像素，再允许下发硬件；cache/profile 自有 fill dispatch 也先做同一证明；
- AppLVGL page root（或仍拥有它的 parent/screen）若被外部直接删除，会绕过 SDK 安全点的 animation detach + post-verify；DELETE event 已不能取消正在发生的删除 → 现在除安全回收 timer/context 外，同时记 `external_root_deletes + lifecycle_failures`，由既有长稳 guard 停止喂狗取证；正常 `PageClose*()` teardown 通过 `sdk_delete_in_progress` owner 标志让常驻 DELETE observer 忽略 SDK 自身删除，不再为了避免误记而在销毁前动态 shrink event array；
- `AppAssets_Load/PrepareCache()` 冷读期间若未来引入新的 Reload owner，可能把跨 generation 的 entry/data 组合发布 → 冷读前后 package generation 必须一致才发布；
- ready cache 若 metadata 被破坏，旧实现只比较 generation → 现在同时验证 storage/size/capacity/format/generation/epoch 形状；
- 文档承诺 `BOARD_ASSET_FORMAT_<SYMBOL>`，但早期头文件只生成 `BOARD_ASSET_FORMAT_VALUE_<SYMBOL>` → 现在生成文档名字并保留旧名字为兼容别名；
- 既有 LVGL Demo 两套 cold atlas 仍直接调用 `BoardAssets_ReadAsset()`，没有实际验证接手人包装链 → 正式 cold-load 已改用 `AppAssets_EnsureView()`，Factory owner 仍保留在 BoardAssets；
- W25Q64 Init 只验证 `HCLK/FlashSize`，Status/后续物理访问可能在 generated QSPI handle 或 kernel 漂移后继续运行 → 现在先回读 QSPI RCC source（必须仍为 `.ioc` 的 D1HCLK），再用 `HAL_RCC_GetHCLKFreq()` 得到 kernel，并冻结 prescaler/FIFO/sample shift/CS/clock mode/bank/single-flash/geometry 合同；所有非空数组访问都会运行期 O(1) 复核，漂移即 `PERIPHERAL + ready=0`；
- W25 合同 helper 失败会释放 owner，调用者若再从全局 `last_status` 取返回值会给未来多-owner 扩展留下覆盖窗口 → 当前调用保存 helper 局部 status 并原样返回。

### 交接 5：当前已经通过什么，什么还没有通过

本轮当前已有的**源码/host 证据**（本轮收口后重新执行；只代表 host/static）：

```text
AppLVGL parent-depth mock：PASS
  - parent 链超过固定深度后 fail closed，不进入永久循环

LVGL Demo bounded teardown mock：PASS
  - 递归深度异常阻止 cleanup，verify/depth/fallback 统计同步发布

LVGL checked arithmetic mock（ASan+UBSan）：PASS
  - 32-bit 乘法/二维 offset/footprint
  - INT32_MIN 负坐标裁剪
  - 极端 area 差值/point offset 拒绝
  - 正常 RGB565 stride 通过；超大 width 在进入原始 `width*bpp` helper 前 fail closed
  - DMA2D PL/NL/line-offset 边界：0x3FFF 像素/0xFFFF 行合法，超位宽 width/height、非整像素 stride、>0x3FFF line-offset 全部 fail closed

AppAssets failure-injection mock（真实 app_assets.c，ASan+UBSan）：PASS
  - partial read failure -> old view stale
  - package generation 冷读中变化 -> 不发布新 cache/view
  - Invalidate/Reload stale、cache epoch exhaustion
  - EnsureView hot reuse 不重复底层读取

BoardAssets/HAS2 package/factory mock（真实 board_assets.c，8 MiB NOR 模拟，ASan+UBSan）：PASS
  - required source 缺失在 erase 前失败
  - catalog 自动布局/alignment/manifest + payload CRC
  - Reload generation 失效
  - final COMPLETE Header 写失败 -> 半包永不 package_ready

W25Q64 checked/owner mock（真实 w25q64.c，ASan+UBSan）：PASS
  - cross-page checked program、0->1 conflict、checked erase、BP protect
  - IPSR/PRIMASK/BASEPRI/FAULTMASK reject、Recover
  - runtime QSPI contract drift -> PERIPHERAL、无 Flash 命令、ready=0

严格语法/静态检查：
  - W25Q64 SR3 policy AUTO/FORCE_OFF/FORCE_ON 三条编译路径：PASS
  - BoardAssets Factory=0/1 两条编译路径：PASS
  - AppAssets 使用真实项目头的 host syntax：PASS
  - Clang analyzer：W25Q64 / AppAssets / BoardAssets-HAS2 当前可独立分析源码无路径报告
  - Keil uvprojx/uvoptx XML parse：PASS
  - 工程 79 个 FilePath 中 39 个随包存在、40 个仍是精简包未交付的 generated/HAL/Pack 依赖
  - App/LVGL/BSP 当前 36 个 C/H delimiter + preprocessor balance：PASS
```

**尚未完成，因此绝对不能写成 Production R9：**

- 当前精简交接包仍缺原上传包中未提供的完整 generated/HAL/Pack 源文件，无法在本环境做真正 Keil ArmClang V6.24 `Rebuild All`；
- 新增 SDK 尚未在目标板完成最终 smoke/1000 次 churn/数小时长稳；
- W25Q64 checked API、AppAssets self-test/EnsureView 尚需目标板确认真实器件/BOM/保护状态；
- 原两份长期 LVGL Fault 的源码修复候选已经加强，但是否最终关闭仍必须由同一固件对应 `.axf + .map` + 真机长稳验证。

### 交接 6：接手人注意事项——推荐验证顺序

按以下顺序执行，不要一上来重开旧 Stage benchmark：

```text
1. CubeMX/Keil：恢复完整 generated/HAL 文件 -> ArmClang V6.24 Rebuild All
2. 保存本次烧录对应 .axf + .map
3. 上电执行 status/help，确认 LVGL SDK / AppAssets / W25Q64 diagnostics 正常
4. 建一个最小 AppLVGL 页面：open/close + page-owned timer + event callback 内 close
5. 连续页面 open/close >=1000 次，确认 extRoot/lifecycle/depth/verify/genEx 均为0、pages_active 回0
6. 选一个 catalog 测试资源：APP_ASSET_CACHE_DEFINE + EnsureView；确认首次冷加载，后续 Ensure 不重复 QSPI
7. 受控开发构建中验证 asset reload 后旧 view stale、新 Ensure 重建；Production 保持 boot storage self-test=0
8. 如需 W25Q64 读写 bring-up，只在保留测试 sector 使用 checked API/self-test；IWDG 启动后禁止 destructive self-test
9. 执行普通 `lvgl` 6s 自动轮播，覆盖原故障窗口并继续数小时/过夜；同时 Camera/UART smoke 回归
10. 全部门禁通过后，才允许把本文顶部状态升级为 Production Board-Qualified Final R9
```

**交接核心原则：让底层性能越来越深，让普通业务 API 越来越浅。** 页面接手人主要写标准 LVGL + `AppLVGL` owner；资源接手人主要写 catalog + `AppAssets_EnsureView()`；只有 BSP/Factory/bring-up 才直接进入 W25Q64 checked/raw 层。任何为了“方便”而绕过 lifecycle、Asset ID、ownership、Cache 或保护状态的改法，都属于回归。

---

## R9 长稳恢复 + W25Q64 资源层（当前 Source Candidate，R8 仍为已签字回退基线）

> **版本关系：** R8 仍是最近一次已由项目所有者完成真机签字的 Board-Qualified 基线；R9 在其上新增长期运行故障守护和板载 W25Q64 资源层，因此在重新完成 Keil/真机长稳门禁前只能称为 Source Candidate。R9 不修改 Stage-20/R2 的 LVGL 渲染性能链，也不改变 SPI5 80 Mbit/s、FTH4、DMA2D、WT/WB/NC SDRAM 或 Camera R8 所有权修复。项目所有者在本轮明确：**所有外设/引脚 ownership 以 CubeMX `.ioc` 为唯一真源；CubeMX 正常生成的 `main.c`/外设文件不受“手写代码尽量不改 main.c”限制。**

### R9.1 为什么先处理“长时间运行死机”

静态复审能够确定一个发布行为问题：原 `FaultDiag_ExceptionC()` 在 HardFault/MemManage/BusFault/UsageFault 后会永久停在 `NOP` 循环，因此任何罕见 Cortex-M Fault 在用户眼里都会直接表现为“设备永久死机”。在没有死机现场 `[FAULT]` 串口输出、PC/CFSR 或调试器快照的前提下，不能诚实地把某一个具体 Fault 触发源冒充成唯一根因。

R9 因此先把长期运行的**失效模式**改成可检测、可收敛、可恢复：

1. `FaultDiag_Init()` 在最早业务入口保存 `RCC->RSR`，下次启动可以判断上一轮是否由 IWDG1 超时拉回复位；
2. 所有慢启动完成以后，`App_Init()` 才启动独立看门狗 IWDG1，名义超时约 8 秒；
3. **只有 `App_Run()` 完整走完一轮且全部守护仍健康时才喂狗**，ISR、DMA callback、LCD/LVGL Service 都禁止私自喂狗；
4. 原 Cortex-M Fault 终点仍保持不可返回，先用 fault-safe USART1 寄存器输出 `[FAULT]`。当前版本除 `TYPE/CFSR/HFSR/BFAR/MMFAR/PC/LR/xPSR` 外，还保存 stacked `R0-R3/R12`、异常入口 `FRAME`、`CONTROL/PRIMASK/BASEPRI/FAULTMASK`、`CCR/SHCSR/ICSR/DFSR/AFSR`，并在 PC 位于内部 Flash 时输出 PC 附近 Thumb halfword；随后等待 IWDG 复位，不做危险异常返回；
5. 主循环每轮只扫描固定 256B 栈底 guard；LVGL 每 1 秒只检查**固定地址 allocator pool red-zone**，不再让长期运行守护周期性进入 TLSF free-list。深度 `lv_mem_test()` 仅保留在 LVGL 初始化和人工/受控诊断 API 中；原因是 allocator 元数据若已经损坏，深遍历本身可能先以坏指针触发 BusFault/UNALIGNED，从而把“诊断器最后一击”误当成原始写坏源；
6. 一旦栈 guard、LVGL allocator red-zone 或场景 teardown 后置条件被证明失败，立即进入 `FaultDiag_GuardPanic()`：关闭普通 IRQ/USART1 DMAT，绕过 UART ring/DMA 直接轮询 TDR 输出 `[GUARD]`，随后只等待 IWDG 复位；任何已经无法证明内存/生命周期安全的状态都禁止继续跑复杂诊断或继续喂狗；
7. `status` 的长稳关键行包括 `STACK`、`WDG`、`LVGL MEM ... guards/bad/fail` 与 `LVGL sceneLife ... blocked/verify`。正常长期运行要求 `guard=1`、足够的 `margin`、`guardMask=0`、allocator guard `bad=0/fail=0`、scene teardown `blocked=0/verify=0`、`bootIwdg=0`。如果发生自动恢复，下次启动会打印 `previousIWDG=1`。

这套策略的目标不是“用看门狗掩盖根因”，而是把过去的永久黑死转换成：**先尽量留下 Fault/Guard 证据 -> 停止扩大破坏 -> 硬件复位 -> 启动时明确报告上次 IWDG 复位**。若 R9 长测仍出现 `previousIWDG=1`，必须保存复位前最后一条 `[FAULT]`/`[GUARD]` 和复位后的首个 `status`，再按 PC/CFSR/guardMask 继续定位真正触发源。

### R9.2 板载 W25Q64 硬件合同

项目所有者已经确认当前实物为 32 MiB SDRAM；板载额外 NOR 为 W25Q64，标称 64 Mbit = 8 MiB。根据项目所有者提供的开发板引脚表与当前权威 `.ioc`，W25Q64 的六根 QUADSPI 信号都实际连接 MCU，并全部由 CubeMX 占用；当前驱动为了量产稳定性仍只使用 1-1-1 SDR 指令/地址/数据，因此运行协议只消费 IO0/IO1，但 IO2/IO3 仍必须留在 `.ioc` 中表达真实板级连线、防止后续开发误分配。CubeMX 固定 ownership 为：

```text
PG6  = QUADSPI_BK1_NCS
PF10 = QUADSPI_CLK
PF8  = QUADSPI_BK1_IO0
PF9  = QUADSPI_BK1_IO1
PF7  = QUADSPI_BK1_IO2
PF6  = QUADSPI_BK1_IO3
```

**`.ioc` 是外设/引脚唯一真源。** `MX_QUADSPI_Init()` / `quadspi.c/.h`、GPIO AF、RCC QSPI kernel 均由 CubeMX 生成链管理；`BSP/Storage/w25q64.c` 只能消费 `hqspi` 和 HAL_QSPI API，禁止再次手工打开 RCC、配置 GPIO 或直接重写 QUADSPI 寄存器。这样未来重新打开 `.ioc`/Generate Code 时 CubeMX 能正确发现引脚占用并避免冲突。

第一版稳定性优先策略：

- QUADSPI kernel 由 `.ioc` 显式选 `D1HCLK/HCLK3=240 MHz`；`ClockPrescaler=5`，串行时钟 40 MHz；
- 目标串行时钟固定 40 MHz；
- NCS 内部上拉；
- 使用 1-1-1 SDR 间接指令，不启用 QE/四线 hot path；
- 支持 JEDEC ID、Fast Read、Write Enable、Page Program、4 KiB Sector Erase、64 KiB Block Erase、Status-1/2、66h/99h Reset；
- **不要把“W25Q64”三个字当成唯一寄存器 ABI。** 较新的 JV 风格器件提供 `0x15` Status-3/WPS，而较老 FV 风格器件只定义 SR1/SR2，常见 JEDEC `EF 40 17` 本身不足以可靠区分所有板上批次。`w25q64.h` 因此提供 `BSP_W25Q64_SR3_POLICY=AUTO/FORCE_OFF/FORCE_ON`：开发板 BOM 未锁定时默认 AUTO；量产 BOM 明确后必须固定 OFF/ON；`status` 会打印 `sr3Pol/Sup/Val`，无有效 SR3 时禁止解释 WPS；
- Program/Erase 前只读检查 SR1.BP、SR2.CMP；仅当 SR3 有效时才解释 WPS。若 WPS=1，当前 BSP 不拥有 Individual Block Lock 策略，因此保守返回 `PROTECTED`；**驱动绝不自动清 BP/CMP/WPS/QE，也不发送 Individual Block Unlock**；
- 所有地址范围用“剩余容量”方式检查，避免 `offset+length` 溢出；Page Program 自动切 256B 页，每页重新 WREN 并读回 WEL；EraseRange 仅在 64 KiB 对齐且剩余范围完整覆盖时使用 Block Erase，否则回退 4 KiB Sector；
- `BSP_W25Q64_Verify()` 提供逐字节 read-back 和首个 mismatch 绝对偏移；`BSP_W25Q64_CheckErased()` 可验证整段是否全为 `0xFF`。这两个接口属于 factory/bring-up，不代替 HAS2 payload CRC；
- 所有 BUSY/FIFO/TCF 等等待都有毫秒超时，HAL/QSPI 或 BUSY 超时后使 `ready=0`；调用者先保存 stats，再显式 `BSP_W25Q64_Recover()`/重新 JEDEC，不做失败点无限重试；
- 当前没有把程序代码放到 QSPI，也没有做 XIP；内部 Flash 继续只承担代码，W25Q64 用作静态资源仓库。

### R9.3 W25Q64 冷资源层：HAS2 Asset Directory + 自动 offset 管理

R9 当前不再把 W25Q64 只当“一个固定字体地址”。资源格式升级为 **HAS2 + Asset Directory**，业务代码只认稳定 `Asset ID`，不再手写单项 Flash offset。

当前已经评估全部 LVGL 大静态/半静态对象：

| 资源 | 字节数 | 处理策略 | 原因 |
|---|---:|---|---|
| `FONT6X12` | 1,140 B | W25Q64 冷副本 -> AXI SRAM hot cache | 启动读一次，LCD 热路径不访问 QSPI |
| `LVGL_ROT_ATLAS` | 518,400 B | W25Q64 冷副本 -> WB SDRAM hot cache | 400 帧 ARGB8888，生成后永久只读 |
| `LVGL_TILE_ATLAS` | 2,076,672 B | W25Q64 冷副本 -> WB SDRAM hot cache | 768 帧 ARGB8888，生成后永久只读 |
| `LVGL_FONT_UI_14` | 8,949 B | W25Q64 AFN1 冷副本 -> WB SDRAM -> `lv_font_t` | A8 UI 字形，页面热路径不读 QSPI |
| `LVGL_FONT_UI_18` | 13,290 B | W25Q64 AFN1 冷副本 -> WB SDRAM -> `lv_font_t` | A8 UI 字形，页面热路径不读 QSPI |
| `LVGL_FONT_UI_24` | 20,749 B | W25Q64 AFN1 冷副本 -> WB SDRAM -> `lv_font_t` | A8 UI 字形，页面热路径不读 QSPI |
| `s_rot_cache_dsc[]` / `s_tile_sprite_cache_dsc[]` | 运行时描述符 | 继续 RAM/SDRAM 重建 | 内含运行时指针，不能作为可移植冷二进制 |
| `s_batch_tile_state[]` / `s_batch_commands[]` | 运行状态 | 继续 SDRAM | 每帧/每动画更新，不是静态资源 |
| `s_batch_layer_pixels[]` / LVGL draw buffers / heap | 热工作区 | 继续 WT SDRAM | 每帧改写，严禁放 NOR |
| 场景名、palette、sin/cos/size 小表 | 仅几十～几百 B | 留内部 Flash | 搬迁收益小于目录/读取开销 |

同时扫描了 App/BSP 其它静态只读表：OV2640 最大两套寄存器配置约 354/348 B，DSP FIR/biquad、Cube 顶点/面、LCD 测试色表等也都只是几十～几百字节；这些内容与驱动/算法代码强耦合，迁入 W25Q64 反而增加启动依赖和版本管理成本，因此本轮不迁。**当前全项目真正具备“生成后只读 + 可在启动阶段一次性加载”条件并已经纳入 HAS2 的对象，就是 6x12 字体、两套 LVGL atlas 与三套 UI AFN1 字体。** `lv_font_t`/image descriptor 等含运行时指针的对象仍只在 RAM 重建。

因此当前 HAS2 required payload 合计 **2,639,200 B**，其中三套 UI 字体合计 **42,988 B**；自动对齐后的 package logical end 为 `0x28560D`。LVGL 运行时仍使用原来已经真机验证的 WB SDRAM atlas，DMA2D/Direct/Ultra/SPI5 hot path 不变：

```text
W25Q64 HAS2 cold asset
        ↓ 启动时一次性 Read + CRC32
WB SDRAM existing hot cache
        ↓ rebuild lv_image_dsc_t / register immutable source
DMA2D / Direct RGB565 / Ultra
```

**严禁把 scene 8 每帧读取改成 QSPI 直读。** 40 MHz 1-1-1 W25Q64 是冷仓库，不是 framebuffer 或 DMA2D 高频源。

#### R9.3.1 接手人注意事项——新增资源的唯一入口

`BSP/Storage/board_assets.h` 的 `BOARD_ASSETS_CATALOG(X)` 是逻辑资源唯一声明表。每一项只写：

```text
symbol / stable ID / format ABI / size / alignment / flags
```

**没有 offset 字段。** 新增图片、中文字体、图标包、动画帧等冷资源时：

1. 在 catalog 增加一行稳定 ID、format、size；
2. factory 构建由资源 owner 用 `BOARD_ASSETS_FACTORY_SOURCE_AUTO(ID, array)` 提供数组/静态对象；字节数自动取 `sizeof`，误传指针或大小不符会在擦除前失败；
3. 正式代码只调用 `BoardAssets_ReadAsset(BOARD_ASSET_xxx, dst, bytes)`；
4. 不修改 allocator，不修改旧资源地址，不在页面代码出现 `0x00xxxx` W25Q64 偏移。

最短“新增资源三步法”示例（伪代码，只展示开发入口）：

```c
/* 1) board_assets.h：只分配新的稳定 ID/format/size；绝不填写 offset。 */
#define BOARD_ASSETS_MY_ICON_PACK_BYTES  32768UL
/* 在现有 BoardAsset_Format 枚举中追加；已发布值禁止复用。 */
/* 已发布 format 值 0x00010001..0x00060001 已占用；新资源必须追加全新值。 */
/* BOARD_ASSET_FORMAT_MY_ICON_PACK_V1 = 0x00070001UL */

/* 在 BOARD_ASSETS_CATALOG(X) 末尾追加： */
X(MY_ICON_PACK, 7U, BOARD_ASSET_FORMAT_MY_ICON_PACK_V1,
  BOARD_ASSETS_MY_ICON_PACK_BYTES, BOARD_ASSETS_DEFAULT_ALIGNMENT,
  BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE)

/* 2) factory owner：只交“ID -> 数据”，size 对数组自动 sizeof。 */
const BoardAssets_FactorySource sources[] = {
    BOARD_ASSETS_FACTORY_SOURCE_AUTO(BOARD_ASSET_MY_ICON_PACK, my_icon_pack_pixels)
};

/* 3) 正式运行：只按 ID 读取，业务层不认识 W25Q64 地址。 */
BoardAssets_ReadAsset(BOARD_ASSET_MY_ICON_PACK, hot_cache, sizeof(hot_cache));
```

若资源不是量产必需，可使用 `BOARD_ASSETS_FLAGS_OPTIONAL_HOT_CACHE`；required/optional 的差异只影响包兼容与 factory 缺源策略，不改变“禁止手写 offset”的原则。`asset list` 可以查看 allocator 最终分配地址，但该地址始终只是诊断输出。

Factory allocator 当前默认按 **256B Page Program 边界**紧凑排列，整包擦除范围自动向外扩展到 **4 KiB Sector**；64 KiB 对齐的大段自动使用 `0xD8 Block Erase` 加快首刷。最后一个 `0x7FF000..0x7FFFFF` 自检扇区是硬上限，allocator 永不越过。进入擦写阶段前 RAM 中的旧 manifest 会立即失效；因此即使本次 erase/program 中途失败，`package_ready` 也不会继续错误指向已被擦掉的旧 offset，已加载到 RAM/SDRAM 的 hot cache 则保留用于安全可见回退。

当前六项 required 资源在现版本会自动得到：

```text
0x000000..0x000FFF  HAS2 Header + Directory
0x001000            FONT6X12          1,140 B
0x001500            LVGL_ROT_ATLAS    518,400 B
0x07FE00            LVGL_TILE_ATLAS   2,076,672 B
0x27AE00            LVGL_FONT_UI_14   8,949 B
0x27D100            LVGL_FONT_UI_18   13,290 B
0x280500            LVGL_FONT_UI_24   20,749 B
0x28560D            当前 logical package end
0x286000            factory erase end（4 KiB 向上对齐）
...                  剩余可分配 5,741,043 B
0x7FF000            self-test sector，禁止生产资源
```

**上面 offset 只用于本版本诊断，不是开发合同。** 以后 catalog 中前面的资源尺寸变化时，后面的地址会自动移动；业务代码必须继续只按 ID 使用资源。

因为 UI14/UI18/UI24 被定义为 required，旧的“三资源 HAS2”会被当前固件按 required completeness 正确判为不兼容。升级到本版本时必须用一次 Factory 构建重新生成六资源 HAS2；随后恢复 `BOARD_ASSETS_FACTORY_ENABLED=0` 的正式固件。不能为了兼容旧包把 required 字体降级成 optional。

目录项保存 `id/format/offset/size/crc32/flags`。Manifest CRC 覆盖 Header + Directory；每个 payload 又有自己的 CRC32。已知 required 资源缺失、format/size 不匹配、范围重叠、越过 self-test、目录 CRC 错都会拒绝把包标记为 ready。未来增加 optional 条目时，旧固件可以忽略不认识的 optional 项；不认识的 required 项必须拒绝，不能假装满足生产合同。

LVGL atlas 的 `format` 是二进制 ABI 版本：**如果 atlas 生成算法、帧几何、颜色格式、样式语义发生会改变像素解释/视觉结果的变化，即使总字节数碰巧不变，也必须递增对应 `BOARD_ASSET_FORMAT_*`。** 这样旧 W25Q64 atlas 会被自动判为不兼容并重新 factory provision，而不是静默加载旧视觉数据。

#### R9.3.2 串口开发诊断

新增：

```text
asset list
```

该命令只读已经缓存的 manifest/catalog 元数据，不扫描 MiB 级 payload，因此可以在长稳运行期间安全使用。它会打印每个 Asset ID/name、是否 present、自动分配 offset、size、alignment、CRC 和 flags；`assetErr` 同时打印数值和 `MANIFEST_CRC/ASSET_CRC/FACTORY_SOURCE/CATALOG` 等稳定短名，避免接手人再手查枚举。**打印出来的 offset 仅用于诊断，禁止复制回源码成为硬编码。**

### R9.4 空白/旧版 W25Q64 的完整冷资源首刷

正式产品构建默认：

```text
BOARD_ASSETS_FACTORY_PROVISION_ALL=0
BOARD_ASSETS_FACTORY_PROVISION_FONT=0
```

旧 `BOARD_ASSETS_FACTORY_PROVISION_FONT` 宏继续保留兼容，但在 HAS2 阶段它等价于“启用完整冷资源 package factory”，新开发统一使用：

```text
BOARD_ASSETS_FACTORY_PROVISION_ALL=1
```

第一次给空白 W25Q64、旧 HAS1 字体-only 包、或 atlas ABI 升级后的板子首刷：

```text
1. Keil 临时增加 BOARD_ASSETS_FACTORY_PROVISION_ALL=1
2. Rebuild All，烧 MCU 内部 Flash
3. 上电后 BoardAssets 先识别 W25Q64 / 现有 manifest
4. 若完整 HAS2 包已经有效，两套 atlas 直接从 W25Q64 读取，不重复擦写
5. 若包缺失/旧版/损坏：
   - LVGL 使用与正式代码完全相同的算法在既有 WB SDRAM hot cache 生成 ROT/TILE atlas
   - BoardAssets 自动收集内建 FONT6X12 + 两个 owner source，并在**任何擦除发生前**先验证 source/size/ABI/catalog 完整性
   - 自动计算 offset，立即让 RAM 中旧 manifest 失效，再擦除目标 package 范围
   - **整段擦除后逐字节确认全为 `0xFF`**；失败记录首个 erase residue 绝对偏移并停止
   - 逐项 Page Program；每个 payload 写完后执行逐字节 `BSP_W25Q64_Verify()`，失败记录首个 mismatch offset
   - Directory 写入并 read-back verify
   - **Header/COMPLETE 最后提交**，作为 package 发布点；Header 自身也必须 read-back verify
   - 最后重新走正常 manifest/payload CRC 读取链，只有全部通过才把 package 标记 ready
6. UART 执行 status + asset list，确认 pkg=1、font/rot/tile 都存在、CRC 无失败；若 factory 失败，同时保存 `verifyMismatch/eraseResidue` 与 QSPI `op/status/lastErr/HAL`
7. 删除 BOARD_ASSETS_FACTORY_PROVISION_ALL=1
8. 再次 Rebuild All 并烧正式固件
9. 正式固件应从 W25Q64 直接加载两套 atlas，LVGL production fallback=0
```

Factory 阶段可能需要生成并写入约 2.48 MiB 图集，因此刻意放在 **IWDG 启动之前**；正常正式固件只做约 2.48 MiB 顺序读取 + CRC，也在 IWDG 启动之前完成，不让合法冷启动时延触发运行期看门狗。

旧 8192B `HAS1` 字体-only 镜像不再代表当前生产资源包，已移到：

```text
Assets/Legacy/W25Q64_ASSETS_R9_HAS1_FONT_ONLY.bin
```

它只用于历史兼容/恢复验证，**不得再作为 HAS2 量产镜像烧录**。当前两套 atlas 由 LVGL 9.5 当前 SW renderer/项目算法生成，精简交接包没有完整 LVGL host build 环境，因此本包不伪造一个离线 atlas BIN；当前可靠首刷路径就是上述 factory build。以后如果生产线需要外部烧录器镜像，应从通过真机门禁的 factory 资源导出/固化，而不是人工拼接 offset。

### R9.4.1 本轮长稳前静态修复（仍需真机门禁）

本轮在不改变 Stage-20/LCD/Camera 性能链的前提下收敛了以下确定问题/鲁棒性缺口：

- `help` 原单条命令表超过 `BSP_Printf()` 511B 有效上限，导致整条必丢且 `printfDrop` 增长；现已按功能拆成多条短消息，不扩大 UART buffer 掩盖问题；
- `[GUARD]` 原走普通 TX ring，若 fatal 时 TX 正忙/backlog，主线程进入死循环后下一 chunk 无人 kick，关键证据可能留在 ring 直到 IWDG 复位；现改为 FaultDiag direct USART1 输出；
- 栈 guard 失败后原代码在恰逢 heap 深检窗口时仍可能继续执行 `lv_mem_test()`；现栈失败立即 panic。随后本轮又把长期运行 heap 守护进一步收敛为固定 red-zone 检查，周期守护不再进入 TLSF free-list；
- UART TX 增加 250ms in-flight watchdog：若 DMA start 已成功但既无完成也无 error callback，主循环会原子退休不确定 chunk、走既有 abort/retry 链，并在 `status` 报 `txBusy/age/timeout/recover`；
- 旧 HAS1 兼容解析继续校验 `font_offset + font_bytes <= total_bytes`；当前 HAS2 进一步校验每个目录项的 ABI、alignment、范围、重叠、required 完整性、manifest CRC 和 payload CRC；
- W25Q64 Program/Erase BUSY timeout 或 HAL QSPI 事务失败后统一使 `ready=0`，禁止在无法证明器件状态时继续操作；重新使用必须再次 `BSP_W25Q64_Init()`/JEDEC。

这些修复完成后仍属于 **R9 Source Candidate**；必须通过下述真机门禁才能升级标签。

### R9.4.2 2026-08-30 LVGL 长稳 Fault 复审与本轮修复候选

项目所有者在 normal UART 命令 `lvgl` 进入自动轮播后，长时间运行曾留下两份真实 Fault：

```text
[FAULT] TYPE=USAGEFAULT CFSR=0x01000000 HFSR=0x00000000 BFAR=0x00000000 MMFAR=0x00000000
[FAULT] PC=0x0808F6DA LR=0x0801564F xPSR=0xA1001C00 EXC_RETURN=0xFFFFFFE9
[FAULT] MSP=0x20001F28 PSP=0x00000000 GUARD=0x00000001

[FAULT] TYPE=BUSFAULT CFSR=0x00008200 HFSR=0x00000000 BFAR=0x00069C21 MMFAR=0x00069C21
[FAULT] PC=0x0808F6D2 LR=0x0801564F xPSR=0x21000000 EXC_RETURN=0xFFFFFFE9
[FAULT] MSP=0x20001F28 PSP=0x00000000 GUARD=0x00000001
```

当前可确定的解释边界：

- `0x01000000` 是 UsageFault `UNALIGNED`；`0x00008200` 是 BusFault `PRECISERR + BFARVALID`，第二次精确坏访问地址为 `0x00069C21`；
- 两次 PC 仅相差 8B、LR 完全相同，且主栈底 `GUARD=1`，更符合“同一调用路径拿到已经损坏/非对齐的对象或 allocator 指针”而不是简单 MSP 栈底溢出；
- `EXC_RETURN=0xFFFFFFE9` 带扩展 FP 上下文，但当前 Fault handler 对异常入口 core frame 的 `R0..xPSR` 解码方式仍正确；
- **原崩溃版本的 `.axf/.map/.lst` 不在精简包中，因此禁止把 `0x0808F6D2/DA` 或 `0x0801564F` 伪造映射到某一源码行。** 下一次 Keil 长稳必须保存与固件完全一致的 `.axf + .map`，若再 Fault 才能做确定符号反查；
- 因此本节把“已经找到的确定性源码缺陷”和“很可能相关但尚需真机证明的防护”分开记录，不能宣称仅靠静态阅读已经数学证明这两次 Fault 的唯一根因。

本轮分模块静态审计找到并修复的**确定性生命周期缺陷**：benchmark/profile 重建路径会先把 `s_benchmark_mode=1`，旧 `demo_build_scene()` 随后跳过普通 animation teardown，却仍可能执行 `lv_obj_clean()` 重建对象树；这允许仍由 `lv_anim_t.var` 引用的旧 `lv_obj_t` 被释放。某些 fast-churn 合同不满足时，旧路径也可能只记 fallback 统计而继续 cleanup。现在统一要求：

```text
任何 scene / benchmark / profile rebuild
        ↓
关闭旧 Stress Direct marker / Ultra owner
        ↓
按快速合同 detach；合同不满足则真正回到逐对象树安全 teardown
        ↓
使用公开 lv_anim_get(obj, NULL) 对旧树逐节点验证“无 live animation 引用”
        ↓
只有后置条件成立才允许 lv_obj_clean()
        ↓
否则 blocked/verify 计数锁存，旧树不释放，App 长稳守护进入 GuardPanic/IWDG
```

这条缺陷能真实造成 use-after-free/TLSF 元数据后续被踩，是当前最强的上游候选之一；但在没有旧 `.map/.axf` 与修复后同条件真机长稳结果前，仍不把它写成两份 Fault 的“唯一根因”。

同时完成以下长稳硬化，用来让下一次问题更早、更确定地暴露：

1. **TLSF pool 隔离。** 4 MiB extra heap 不再把多个 pool 裸连续注册；每个 pool 前后由固定 32B cache-line red-zone 隔开，red-zone 不属于 allocator。运行期只读固定哨兵，不遍历 free-list；`status` 的 `guards/bad/fail` 是长稳硬证据；
2. **深度 allocator 测试降级为人工工具。** `lv_mem_test()` 仍在初始化和 `LVGL_Port_TestAllocatorIntegrity()` 中可用，但不再由长期守护周期触发。这样若 TLSF 元数据已经损坏，不会让诊断遍历成为首先 Fault 的指令；
3. **Direct RGB565 目标 ownership 收紧。** 专用 compositor 不再接受“任何 WT SDRAM 地址”，只接受 Port 自己固定的 FULL-render A/B framebuffer；未来即使 LVGL 在 WT 区建立临时 layer，也不能误被 Direct 当成全屏可写目标；
4. **Direct 错误 fail-safe。** 128 笔 DMA2D 合成任一笔失败会锁存错误并在 `lv_timer_handler()` 完整返回后的安全点关闭专用 Direct，Demo 再恢复标准可见 tile 路径；不会在 draw-dispatch 内重入对象树。若失败前 DMA2D 已经碰过目标 framebuffer，abort 后还会对该固定 A/B 全帧执行 best-effort cache invalidate，避免错误恢复后 CPU 继续看到脏的部分合成内容；
5. **Ultra 同 tick 防双推进。** worker 进入 tick 时快照请求状态；若某 callback 已执行后发现 animation list/count/合同变化，本 tick 直接视为“已消费”，不能再落入 stock worker 二次推进；下一 tick 再安全回 stock；
6. **Fault 证据升级。** 新 `[FAULT]` 会带 `CAUSE` 解码、stacked `R0-R3/R12`、异常入口 `FRAME`、执行屏蔽寄存器、SCB 状态以及内部 Flash PC 周围 halfword。即使接手人暂时没有 `.map`，也能先判断是何种 load/store 与哪个寄存器形成坏地址；正式定位仍以同版本 `.axf/.map` 为准；
7. **未发现需要为本次崩溃改动的冻结链。** LCD/SPI5 DMA one-deep pipeline、Camera R8 CT+NDTR 二次验证、UART 2 Mbaud DMA/recovery、WT/WB/NC MPU/scatter、IWDG 单一 refresh owner 已再次逐模块复查；当前没有找到能够证明会跨区写坏 LVGL WT/TLSF 的新确定性缺陷，因此本轮不为排故擅自改这些已验证参数/状态机。

#### 2026-08-30 后续实板精确 BusFault：event-list 稳定性候选

在完成上述 Source Candidate 后，项目所有者又提供了一次完整实板现场：

```text
[FAULT] TYPE=BUSFAULT CFSR=0x00008200 BFAR=0x0013460C
[FAULT] CAUSE=PRECISERR|BFARVALID
[FAULT] PC=0x08079D70 LR=0x08033379 EXC_RETURN=0xFFFFFFE9
[FAULT] I-2=0x00004366 I0=0x000059BD I+2=0x0000682E I+4=0x00002E00
```

该现场发生在 normal auto-carousel 的 `Motion Cards`，当时 stack guard、LVGL allocator red-zone、QSPI/HAS2 CRC、LCD/SPI DMA、UART 均未报错。项目所有者同时明确：**尚未加入 W25Q64 的旧版本也曾出现过相似卡死/BusFault**。因此虽然 `0x0013460C` 数值恰落在当前 HAS2 tile-atlas 的逻辑 offset 范围，不能再把“W25 offset 被当 CPU 指针”作为首要根因；W25Q64 资源链降级为伴随条件而不是根因假设。

对 faulting Thumb 半字的确定解码为：

```text
0x4366  MULS r6, r4
0x59BD  LDR  r5, [r7, r6]   <-- PRECISERR
0x682E  LDR  r6, [r5, #0]
0x2E00  CMP  r6, #0
```

这组结构与当前 LVGL 9.5 `src/misc/lv_event.c` / `src/misc/lv_array.c` 的 event descriptor 遍历高度吻合：`lv_event_send()` 会取得 `*event_array_at(list, i)` 后读取 `dsc->cb`，而 `lv_array_at()` 的地址公式正是 `array->data + index * array->element_size`。故障现场中 `R1=0x20001A88` 落在活动 MSP 附近、`R2=1` 也与 event send 的栈上 `lv_event_t *` / preprocess=true 形态一致；这只是 ABI/指令形态上的额外吻合，不替代符号证据。**没有与该固件完全一致的 `.axf/.map` 时，这仍是强候选而不是符号级证明。**

另一个值得优先追的数值关系是：`BFAR=0x0013460C` 加上 LVGL WT SDRAM 基址高位 `0xC0000000` 后得到 `0xC013460C`，它确实位于 8 MiB LVGL WT heap 内。故障前 `status` 还给出 `extra=0xC006B020`、`chunk=126976`、`pools=34/34 guards=35`；按当前固定 32B pool guard 布局计算，`0xC013460C` 位于 zero-based 第 6 个 extra pool 内部约 `0xF52C`，并不落在 red-zone 上。因此 `bad=255 fail=0` 只能排除已经穿过 pool 边界的写坏，**不能排除单个 TLSF pool 内部的 event-array/spec-attr/allocator 元数据损坏**。

因此当前更值得验证的是“event-array/data/base 指针是否发生高位丢失或被上游写坏”，而不是“W25Q64 逻辑 offset 被直接解引用”。只有下一次新增的 R6/R7/EA 现场才能证明这一点：若 `EA==BFAR` 且 R7/R6 可解释为 event-array base/index offset，就继续追上游写坏源；否则必须撤销该假设。

当前项目还有一个与 event-list 独立吻合的真实 churn：持久 `s_root` 原来每次进入/离开 Stress 场景都会 `add/remove` `demo_batch_draw_event`；LVGL event remove 的 cleanup 会把 event array resize 到保留项数，因此自动轮播会让同一个长寿命 root 的 event array 周期性 realloc/shrink。`Motion Cards` 本身没有需要长期动态增删的业务 event callback，所以该持久 root 是当前最值得先消除 churn 的对象。

复核 LVGL 9.5 上游实现时还发现一个与低内存/allocator 压力直接相关的接口语义缺口：`lv_event_add()` 分配 `lv_event_dsc_t` 后调用 `lv_array_push_back()`，但**没有检查/传播 `lv_array_push_back()` 的返回值**；而后者在 event array 扩容 `lv_realloc()` 失败时会返回 `LV_RESULT_INVALID`。因此 `lv_obj_add_event_cb()` 返回非 NULL 只能证明 descriptor 本身分配成功，不能严格证明 descriptor 已经进入对象 event array。本项目不能修改交接包外的 LVGL Pack 源码，所以所有依赖 event observer 才能成立的 owner 路径改为“注册前 count + 注册后 count + 尾项 descriptor identity”三重后置验证，失败即 fail-closed。

本轮据此做以下**低风险候选修复/取证增强**，均不改变正常绘制结果或 W25Q64 资源 ABI：

1. `demo_batch_draw_event` 在 `LVGL_Demo_Init()` 中只安装一次；非 Stress/非 compositor 状态依靠回调首行 fast-return。`demo_batch_bind()` 只切换 compositor owner，不再 add/remove root event descriptor；
2. Demo 初始化只有在两个持久 root observer 和首场景均建立成功后才发布 `s_initialized=1`；observer 通过 event-count 增量与尾项 identity 做发布后置验证，底层 event array 扩容失败也会回收未发布 root，消除“descriptor 非 NULL 但 observer 未真正安装”的半初始化状态；诊断 draw probe 同样只有后置验证成功才打开 `SEND_DRAW_TASK_EVENTS`；
3. AppLVGL page root 的 DELETE observer 从创建一直常驻到对象销毁；正常 SDK teardown 使用 `sdk_delete_in_progress` 区分自身删除，不再在 `lv_obj_delete()` 前调用 `lv_obj_remove_event_cb()` 触发一次无必要的 event array resize；root observer 也使用 count + identity 后置验证，建立失败则 page create fail-closed；
4. FaultDiag 裸异常入口在进入 C 前额外冻结 R4..R11 和 Handler-entry MSP，并对当前 16-bit `LDR(register)` 形式重建 effective address。下一次若仍为 `0x59BD`，日志会额外给出 `R4..R11` 以及 `EAOK/EA/RN/RM/RT/IK`；若 `RN=7, RM=6, RT=5` 且 `EA==BFAR`，即可直接区分是低地址 `R7` base 已损坏，还是 `R6` 索引/步长异常。

本轮离线门禁已重新验证：Cortex-M7 Thumb 集成汇编器可接受 `STMIA r3,{r4-r11}` + MSP 快照包装器；`0x59BD` synthetic decoder 在 ASan+UBSan 下得到 `RN=7/RM=6/RT=5` 且可重建 `EA=0x0013460C`；W25Q64/AppAssets/HAS2/AppLVGL-depth/Demo-teardown/LVGL-arithmetic 六组既有 host sanitizer 回归仍全部 PASS，并新增 event-registration postcondition 故障注入测试，证明“`add_event_cb` 返回 descriptor 但 event count 未增加”的上游 push-back 失败形态会被 SDK 拒绝。`status` 的 `LVGLDEMO` 行额外固定打印 `rootEvt=static+verified`，用于上板前确认烧录的确是本轮 event-stability + event-publish-postcheck 候选，而不是旧的 `completed_qspi_hotfix` 目录固件。

下一轮实板必须保存**与烧录固件完全一致的 `.axf + .map`**。如果仍 Fault，除了完整 `[FAULT]` 块，还要保留 R4-R11/EA 行；只有这样才能把 `PC=0x08079D70`、`LR=0x08033379` 从“指令形态强匹配”升级为确定源码符号，并决定是否继续追 LVGL allocator/event header 的上游写坏源。

本节仍是 **Source Candidate 修复记录**。只有同一 `lvgl` normal auto-carousel 条件跑过原复现窗口并继续数小时/过夜、所有新 guard/lifecycle/Direct/Fault 指标正常，才能把“该长稳问题关闭”写成真机结论。

### R9.4.3 接手人注意事项——SDK：把已验证性能/资源链变成普通页面的默认能力（Source Candidate）

本节是 2026-08-30 在 R9 长稳硬化之后新增的**接手人体验层**。目标不是再造第二套 LVGL/W25Q64 框架，而是把已经存在的 Production Port、HAS2、SDRAM ownership 和错误门禁包装成更难误用的薄 API：

```text
普通页面代码
   ├─ 标准 LVGL widget/style/event API
   ├─ AppLVGL：只管理 page/timer/animation owner
   ├─ AppAssets：只用 Asset ID 取得已 CRC 验证的 hot-cache view
   └─ AppFonts：把 AFN1 hot view 发布成标准 lv_font_t
                ↓
       既有 Production Port / BoardAssets / W25Q64
                ↓
 WT/WB/NC SDRAM + DMA2D + LCD async + SPI5 DMA + HAS2
```

**冻结原则不变：** SDK 不改 480/240 MHz、FMC/SDRAM、SPI5 80 Mbit/s、FTH4、15 ms、Direct/Ultra、LCD/Camera/UART ownership，也不允许普通页面直接获得这些底层开关。

#### A. 普通 LVGL 页面：推荐 `AppLVGL` owner，widget 仍然写标准 LVGL

新增：

```text
App/LVGL/app_lvgl.h
App/LVGL/app_lvgl.c
App/LVGL/app_lvgl_internal.h
```

最小推荐写法：

```c
#include "app_lvgl.h"

static uint8_t Settings_Build(AppLVGL_PageHandle page, lv_obj_t *root, void *user)
{
    lv_obj_t *label = lv_label_create(root);
    lv_label_set_text(label, "Settings");

    /* 有周期任务时用 page-owned timer handle；不要保存 lv_timer_t *。 */
    /* AppLVGL_TimerCreate(page, Settings_Tick, 100U, user); */
    return 1U;
}

static AppLVGL_PageHandle s_settings = APP_LVGL_PAGE_INVALID;

void Settings_Open(void)
{
    s_settings = APP_LVGL_PAGE_CREATE("settings", Settings_Build);
}

void Settings_Close(void)
{
    (void)AppLVGL_PageCloseRef(&s_settings);
}
```

接手人仍然直接使用 `lv_label_create/lv_obj_set_style_*/lv_event_*` 等标准 LVGL 9.5 API；`AppLVGL` 只负责最容易在长稳中出错的 owner 生命周期：

- PageContext 来自固定静态 pool，**不使用 malloc**；
- page handle 是 `slot + generation` 值句柄，不向业务暴露可复用的 PageContext 指针；
- timer 也只暴露 generation-safe `AppLVGL_TimerHandle`，不向业务返回 `lv_timer_t *`；
- page/timer generation **绝不回绕**。极端达到编码上限后返回 `GENERATION_EXHAUSTED`，宁可拒绝创建也不能让历史 stale handle ABA 复活；
- `AppLVGL_PageClose*()` 永远只锁存关闭请求。真正对象树 teardown 只能由 `App_Run()` 在 `LVGL_Port_ServiceAfterLCD()` 完整返回后调用私有 `AppLVGL_InternalServiceAtSafePoint()`；该函数只声明在 `app_lvgl_internal.h`，普通页面不能调用；
- 因此按钮 event、timer callback、同步 `lv_obj_send_event()`、build callback 和普通主循环代码都使用同一个 Close API，不需要接手人判断“现在能不能 delete”；
- page-owned timer 在关闭时统一删除；timer callback 内请求删除会先 pause/锁存，等安全点真正 `lv_timer_delete()`；
- `AppLVGL_AnimStartObject/Simple()` 只允许对象属于当前 page root 子树，并从干净 `lv_anim_init()` 重新构造 animation，剥离 `custom_exec/start/get_value/completed/deleted/ext-free` 等高级 lifecycle callback；
- animation teardown 后仍使用公开 `lv_anim_get(obj,NULL)` 二次证明旧树不存在 live animation var 引用，证明失败就冻结旧树并触发全局 lifecycle guard，**不能继续 free**；
- 页面对象树超过 `APP_LVGL_MAX_TREE_DEPTH` 时同样拒绝释放，避免递归证明不完整后继续清理；
- `AppLVGL_PageGetRoot()` 在 close-pending/frozen 后返回 NULL，阻止业务继续往待销毁树上追加对象。

普通页面**不要混用** raw `lv_timer_create/delete()`、raw `lv_anim_start()` 与 AppLVGL owner。SDK 无法替 C 代码追踪一个完全绕过它创建的外部 timer/user pointer；需要高级 lifecycle callback 的特殊页面应显式设计独立 owner 状态机，而不是假装在自动 PageContext 合同内。

`AppLVGL_Init()` 由 `App_Init()` 在 `LVGL_Port_Init()` 成功后调用。创建页面还会检查 `LVGL_Port_IsProductionReady()`；因此普通 SDK 页面创建成功就意味着自己处于当前已验证的 Production Port 环境，自动继承 FULL 双缓冲、WT SDRAM、原生 DMA2D、invalidate batching、deadline gating、15 ms cadence、LCD one-deep wire pipeline 与 SPI5 DMA 收益。

**Scene 8 Direct/Ultra 仍是 Port/Demo 私有专项 fast-path。** 普通页面不需要、也不应该复制它；未满足专项合同的页面继续走标准 LVGL Production 路径。

#### B. 普通 W25Q64 资源：推荐 `AppAssets`，页面不再管理 offset/size/hot-load 状态

新增：

```text
App/app_assets.h
App/app_assets.c
```

最推荐的资源使用模型：

```c
#include "app_assets.h"

/* symbol 必须来自 BOARD_ASSETS_CATALOG(X)。size 自动推导，storage 自动进入 WB SDRAM。 */
APP_ASSET_CACHE_DEFINE(g_logo_cache, MY_LOGO);

static uint8_t MyPage_Build(AppLVGL_PageHandle page, lv_obj_t *root, void *user)
{
    AppAssetView logo;

    /* 可在每次 page enter/build 无条件调用。已有当前 hot cache 时只做 O(1) RAM identity 检查，
       不会重复读取 W25Q64；首次/Invalidate/Reload 后才真正冷加载并 CRC。 */
    if (AppAssets_EnsureView(&g_logo_cache, &logo) != BOARD_ASSETS_OK) return 0U;

    /* logo.data / logo.size / logo.format 现在都是 RAM/SDRAM hot view。 */
    return 1U;
}
```

接手人新增生产资源时仍只有一个逻辑真源：

```text
BOARD_ASSETS_CATALOG(X)
```

catalog 会自动生成 `BOARD_ASSET_<SYMBOL>`、`BOARD_ASSET_SIZE_<SYMBOL>`、`BOARD_ASSET_FORMAT_<SYMBOL>`；`APP_ASSET_CACHE_DEFINE(name,SYMBOL)` 因而不需要业务重复写 size、SDRAM section 或 W25Q64 offset。

推荐接口分层：

```text
普通页面：
  AppAssets_EnsureView()      ← 首选；热时 O(1)，冷时自动 Prepare+CRC
  AppAssets_EnsureCache()
  AppAssets_GetView()/IsViewCurrent()

启动/低频一次性读取：
  AppAssets_Load()
  AppAssets_PrepareCache()/PrepareCaches()

bring-up / 生产诊断：
  AppAssets_RunStorageSelfTest()  ← 只碰永久保留 0x7FF000 最后 4 KiB sector，IWDG 启动后硬拒绝

底层资源层：
  BoardAssets_*               ← HAS2/catalog/factory owner

底层 NOR：
  BSP_W25Q64_*                ← driver/factory/bring-up；普通页面不要直接 Program/Erase
```

`AppAssetView` 是**借用视图**，不是拥有型智能指针。来源 `AppAssetCache` 与 storage 必须比 view 活得久，推荐使用全局/静态 `APP_ASSET_CACHE_DEFINE()`。跨帧长期保存 view 时必须在使用前 `AppAssets_IsViewCurrent()`；更简单的方式是每次进入页面重新 `EnsureView()`。

为了防止 stale view/ABI 错配：

- `BoardAssets_Reload()` 一开始就推进 package generation，所以即使新 manifest 最后加载失败，旧 cache 也立即 stale；
- 每个 `AppAssetCache` 还有独立 `cache_epoch`，每次强制 `PrepareCache()` / `InvalidateCache()` 都先推进。即使 QSPI 读取到一半失败并部分覆盖 buffer，旧 view 也马上失效；
- package generation 与 cache epoch **都不允许回绕**。达到 `UINT32_MAX` 后拒绝重新发布/Prepare，要求重启，不能复用历史 identity；
- `AppAssets_EnsureCache/EnsureView()` 在 cache 已匹配当前 package 时**不会推进 epoch**，因此接手人可以每次 page enter 无条件调用而不制造重复 QSPI 读或无意义 view 失效；
- `BoardAssets_FactoryProvision()` 在 generation 已耗尽时会在任何 erase/program 前返回 `BOARD_ASSETS_ERROR_GENERATION`，不能出现“整包已经重写，最后却无法发布 runtime identity”的半失败状态。

Factory 动态源推荐使用：

```c
BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(MY_LOGO, pixels_ptr)
```

ID 与 size 从 catalog symbol 自动取得，不再依赖 `sizeof(pointer)`，也不允许调用者填写 offset。

#### C. LVGL 字体：`AppFonts` 把 W25 冷数据还原成标准 `lv_font_t`

新增：

```text
App/LVGL/app_fonts.h
App/LVGL/app_fonts.c
App/LVGL/generated/app_fonts_factory_data.inc   // 仅 Factory 构建编入
Tools/generate_app_fonts.py                     // host 生成工具，不参与 MCU runtime
```

当前 catalog 定义 `LVGL_FONT_UI_14/UI_18/UI_24` 三项 required AFN1 资源。AFN1 是 pointer-free little-endian payload：固定 32B header、20B glyph record、A8 bitmap；记录 codepoint、bitmap offset、advance、box、offset、stride，不保存任何 MCU 函数指针。Factory 构建用生成数组写入 HAS2；正式构建 `BOARD_ASSETS_FACTORY_ENABLED=0` 时这些大数组不会编入 MCU 内部 Flash。

运行流程固定为：

```text
W25Q64 HAS2 AFN1
   ↓ AppAssets_EnsureView + payload CRC
WB SDRAM static hot cache
   ↓ AppFonts 格式/边界/排序/bitmap footprint 验证
RAM lv_font_t callback skeleton
   ↓
标准 lv_label / lv_obj_set_style_text_font()
```

普通页面只使用：

```c
const lv_font_t *font = AppFonts_Get(APP_FONT_UI_18);
if (font != NULL) lv_obj_set_style_text_font(label, font, 0);
```

`AppFonts` 发布前除了做所有 offset/footprint 边界检查，还要求 pixel-size 与资源 ID 一致、97 个 codepoint 精确等于 `ASCII 0x20..0x7E + U+00B0 + U+2022`、bitmap 区连续且无重叠/尾随垃圾。callback 每次 glyph 查找只检查当前 AppAssets view 的 generation/cache epoch 并在 SDRAM 中二分 codepoint；不会在绘制热路径触发 QSPI。Reload 后旧 font payload 自动 stale；callback skeleton 本身保持有效，因此已经持有 `lv_font_t *` 的对象不会跳 NULL function pointer，而是让当前字体查询失败并由 LVGL fallback 接管。Production health 还要求三套字体 `all_ready=1`；required font CRC/format 失败不能被默认字体静默掩盖成“发布健康”。

当前字形集合是 ASCII `0x20..0x7E` + `U+00B0` + `U+2022`。中文/图标资源以后用新 catalog ID/format 单独生成，不修改既有 AFN1 ABI。`Tools/generate_app_fonts.py` 只生成 glyph payload；**源字体文件不属于本交接包，也不得被复制进交付物。**

完整 Keil/CMSIS-Pack 环境中的 `lv_conf_cmsis.h` 仍由外部 Pack 管理，因此本轮不能声称已经删除所有 LVGL 内置 Montserrat 数据。板级验证通过后若要实际回收内部 Flash，需要在完整工程里关闭与 AppFonts 重复的内置字号，同时保留一个合法 `LV_FONT_DEFAULT` 作为缺字/异常 fallback。

#### D. 接手人注意事项——W25Q64 底层/bring-up 易用接口

W25Q64 仍保持 1-1-1 SDR、40 MHz、8 MiB 的 R9 硬件合同，但公开 API 已整理成更明确的三组：

```text
只读/诊断：
  BSP_W25Q64_Init / Recover / Read
  ReadStatus1 / ReadStatusRegisters / GetStats

推荐安全写擦：
  CheckProgramCompatible
  ProgramChecked          // 自动跨 256B page，只允许 1->0，完成后 Verify
  EraseRangeChecked       // 自动选 4KiB/64KiB，完成后检查全 0xFF
  Verify / CheckErased

expert/factory legacy primitive：
  Write / EraseSector / EraseRange
```

保护和上下文合同：

- Program/Erase 前会读保护状态；BP/CMP 或有效 SR3/WPS 保护方案不符合预期时返回 `PROTECTED`，**绝不偷偷改 status register、QE、WPS 或 individual lock**；
- SR3 使用 `AUTO/FORCE_OFF/FORCE_ON` 策略兼容 W25Q64 不同代器件，正式 BOM 明确后建议固定策略；
- 所有公开阻塞 QSPI API 由原子 operation owner 串行化；第二调用者返回 `BUSY`，不会碰 HAL；
- ISR/DMA callback 或调用者已经置 `PRIMASK/BASEPRI/FAULTMASK` 时，在触碰 HAL/QUADSPI 前直接返回 `CONTEXT`；
- 超时/外设错误可以使 `ready=0`，调用者先保存 `GetStats()` 证据，再由主循环显式 `Recover()`，驱动不做无限自动重试；
- Init/Recover/只读 Status 诊断以及所有非空 array read/program/erase/verify/check 都会核对当前 generated QSPI handle，并回读 RCC QSPI source 必须为 D1HCLK、由 HCLK 推导 kernel/bus：40 MHz、prescaler/FIFO/sample-shift/CS/clock-mode/bank/single-flash/8 MiB geometry 任一漂移即 fail closed；真正数组访问中的漂移还会撤销 `ready`；
- raw `Write/Erase*` 仍仅用于明确知道 NOR 语义的 factory/expert 场景；接手人默认优先使用 checked API。

#### E. 本轮 hidden-bug 审计已实际覆盖的边界

SDK 在进入本文档前已经专门做过第二轮“检查我们自己新代码”的审计，并修掉以下问题：

1. build callback 内立即 close 时 PageContext 可能在 callback 返回前被释放 → 改为统一 deferred close；
2. 固定 pool 旧 `PageContext *` 槽位复用产生 ABA → 公开改为 `slot+generation` 值句柄；
3. timer 裸指针自然复用 → 改为 generation-safe timer handle；
4. page/timer generation 理论回绕 → 改为不回绕，耗尽后显式拒绝；
5. 普通页面如果能主动调用 teardown Service，可能把同步 event callback 中的 close 拉回当前栈 → Service 移到 `app_lvgl_internal.h`，只有 App 调用；
6. animation template 浅拷贝可能把 custom/lifecycle callback 与内部运行状态带进 owner → 改为从干净 `lv_anim_init()` 白名单重建，且拒绝 duration<=0/已启动模板；
7. `APP_ASSET_CACHE_BIND` 若用 `sizeof(pointer)` 会把普通指针误算成 4B → 容量改为显式参数；推荐 DEFINE 宏仍从 catalog 自动取 size；
8. package Reload 失败后旧 cache 仍可能看似有效 → Reload 一开始推进 package generation；
9. cache 重载 QSPI 中途失败并部分覆盖 buffer 时旧 borrowed view 仍可能 current → 增加 cache-local epoch，并在 Prepare 开始即推进；
10. package/cache identity 理论回绕 → 全部改为不回绕，耗尽后要求重启；
11. generation 已耗尽时 Factory 仍可能先擦写后发布失败 → Factory 在任何 QSPI 修改前硬拒绝；
12. 页面反复进入如果总调用强制 Prepare 会重复读取 MiB 资源 → 新增 `EnsureCache/EnsureView`，当前 cache 热时纯 RAM O(1) 返回；
13. W25Q64 同时进入两次公开 HAL QSPI 路径 → 原子 owner + `BUSY`；
14. ISR/屏蔽超时源的 critical context 进入阻塞 QSPI → `CONTEXT` 硬拒绝；
15. W25Q64 FV/JV 风格 SR3 差异 → status3 policy/support/valid 显式诊断，不盲解未确认的 WPS；
16. AppLVGL parent owner walk 对循环/异常深对象树可能无界 → 固定 `APP_LVGL_MAX_TREE_DEPTH`，越界 fail closed；
17. Demo bulk animation detach 只看全局 remaining 还不足以证明旧树安全 → bulk 后也逐节点 `lv_anim_get()` 验证，树深异常同样阻止 clean；
18. Production Port sticky half-init 仍可能被固定 service point 推进 → `SetActive/Service` 只允许 `LVGL_PORT_INIT_OK`；
19. DMA2D fast-path 多处 32 位乘法、坐标差、`-INT32_MIN`、二维 offset/footprint 和 base+offset 地址形成存在 malformed 输入 UB/回绕 → checked arithmetic 后才做指针/硬件配置；
20. DMA2D stride 如果不是 pixel-size 整数倍会被 output/input offset 整除静默截断；同时 LVGL 9.5 官方 stride helper 内部先做 uint32 `width*bpp`，异常超大 width 可能回绕；STM32H743 DMA2D NLR `PL/NL` 与 OOR/FGOR/BGOR line-offset 还存在有限寄存器位宽 → fast-path 统一整像素对齐，由 checked-stride helper 证明官方 stride 算术，并在硬件启动前验证 `PL<=0x3FFF`、`NL<=0xFFFF`、line-offset<=`0x3FFF`，任一不成立都 fail closed；
21. AppAssets 冷读前后没有 package identity 发布条件 → 现在 generation 必须稳定；cache ready/view 还会验证 metadata 基本形状；
22. catalog format 的文档名与导出名不一致 → 正式生成 `BOARD_ASSET_FORMAT_<SYMBOL>`，旧 `...FORMAT_VALUE_...` 保留兼容；
23. LVGL Demo 的真实 cold atlas 消费者绕过 AppAssets → 正式 W25 cold-load 改用 `AppAssets_EnsureView()`，证明页面推荐链在项目自身也被使用；
24. W25Q64 只在 Init 时部分验证配置 → 现在直接回读 RCC 的 QSPI source，要求仍为 `.ioc` 冻结的 `D1HCLK`，再以 `HAL_RCC_GetHCLKFreq()` 推导真实 240 MHz kernel，并结合完整 generated handle 合同在每次非空物理数组操作前 O(1) 复核；配置漂移撤销 ready；
25. W25 runtime contract helper 失败释放 owner 后读取全局 `last_status` 作为返回值，对未来多 owner 扩展不够封闭 → 保存局部返回 status，不依赖 owner 释放后的全局诊断字段。
26. AppLVGL root/其父树被外部删除会绕过安全点 animation teardown 证明 → DELETE observer 仍只做非递归回收，但同时记 `external_root_deletes + lifecycle_failures`，现有 IWDG lifecycle guard 会取证并收敛；正常 `PageClose*()` 不触发该计数。

本轮 host/mock 证据（**只证明薄 SDK/边界状态机，不替代 Keil/真机**）：

```text
- AppLVGL parent-depth mock：PASS
- LVGL Demo bounded teardown mock：PASS
- LVGL checked arithmetic + DMA2D NLR/line-offset geometry mock（ASan+UBSan）：PASS
- AppAssets failure-injection mock（真实 app_assets.c，ASan+UBSan）：PASS
- BoardAssets/HAS2 package/factory mock（真实 board_assets.c，8 MiB NOR 模拟，ASan+UBSan）：PASS
- AppFonts AFN1/runtime/stale/malformed mock（真实 app_fonts.c + 生成 payload，ASan+UBSan）：PASS；额外验证 pixel-size、固定 97 codepoint、连续 bitmap 布局与 pathological footprint 均 fail-closed
- W25Q64 -> HAS2 -> AppAssets -> AppFonts -> `lv_font_t` 集成 mock（真实 board_assets/app_assets/app_fonts，ASan+UBSan）：PASS；完成首次 hot-cache 后重复 200 轮 glyph callback + `AppFonts_Init()` 的 W25Q64 物理 read 计数保持不变
- HAS2 六资源 Factory/layout/CRC mock（真实 board_assets.c，8 MiB NOR 模拟，ASan+UBSan）：PASS；缺任一 required font 或 source size 错误会在任何 erase/program 前返回 Factory source error
- W25Q64 checked/owner/runtime-contract mock（真实 w25q64.c，ASan+UBSan）：PASS
- W25Q64 SR3 policy=0/1/2 strict syntax：PASS
- BoardAssets Factory=0/1 strict syntax：PASS
- AppFonts Production/Factory 双构建：PASS；Production object 不包含三套 generated AFN1 factory array，Factory object 才编入 payload
- AppAssets real project headers strict syntax：PASS
- Clang analyzer：W25Q64 / AppAssets / BoardAssets-HAS2 当前可独立分析源码未报告路径错误
- App/LVGL/BSP 36 个 C/H delimiter + preprocessor balance：PASS
- Keil uvprojx/uvoptx XML parse：PASS；当前 79 个工程引用中 39 个随精简包存在、40 个仍为原交接包未随附的 generated/HAL/startup/system/Pack 依赖；AppFonts 已加入 uvprojx/uvoptx
```

这些证据不能写成“Keil ArmClang 已通过”或“Board-Qualified”。最终仍服从 R9.5 的 Keil + 真机门禁。

### R9.5 R9 真机签字门禁

R9 不需要重新证明 Stage-20 的 64.x FPS 算法，但必须新增 QSPI 与长稳门禁：

```text
A. Keil ArmClang V6.24 Rebuild All
   - 0 error
   - 不接受本轮新增 warning

B. W25Q64 HAS2 首刷/正式构建
   - JEDEC 厂商=0xEF、容量码=0x17
   - bus≈40 MHz、geom=1
   - `sr3Pol/Sup/Val` 与实际 BOM 一致；Production BOM 已知时建议把 AUTO 固定为 FORCE_OFF/FORCE_ON
   - 若 `prot/wps` 非预期，不允许驱动自动清保护，先按器件 datasheet/BOM 人工确认
   - `asset list`：FONT6X12 / LVGL_ROT_ATLAS / LVGL_TILE_ATLAS / LVGL_FONT_UI_14 / UI_18 / UI_24 六项全部 present
   - 新鲜首刷后 pkg=1、legacy=0、fontReady=1、asset crcFail=0、`verifyMismatch=FFFFFFFF`、`eraseResidue=FFFFFFFF`；若本次启动是先检测到旧 payload CRC 错再成功自动重刷，`crcFail` 可保留该历史证据，此时以 `assetErr=OK + pkg=1 + factory_provisioned=1` 和后续正式构建重新上电的 `crcFail=0` 为准
   - 正式构建 factory=0，LVGL rot/tile source=W25Q64，production fallback=0
   - `status`：`APP-FONT ready=3/3 all=1 ... UI14/18/24=1/1/1`；任一 required font CRC/AFN1 format 失败必须使 LVGL Production health 非 0

C. 原显示性能 smoke
   status
   lvgl scene 8
   - LVGL PROD ready=1
   - health=0 / portHealth=0
   - 146 objects / 363 animations
   - Direct/Ultra ready
   - fallback=0

D. 长稳
   - 直接发送 `lvgl`，保持 normal Demo 6 s auto-scene 轮播，至少覆盖本轮真实崩溃的原复现窗口，并继续持续数小时/过夜
   - 周期 `status`：STACK `guard=1`；WDG `guardMask=0/config=1`；LVGL MEM `guards>0,bad=0,fail=0`；sceneLife `blocked=0,verify=0`；LVGL `health=0/portHealth=0`
   - Direct/native DMA2D/flush/wire/SPI/HAL/DMA/LCD error 不应增长；正常 scene 8 仍应进入 Direct/Ultra 且 fallback=0
   - 不应出现 repeated `previousIWDG=1`
   - 如果自动复位，保存复位前完整 `[FAULT] CAUSE/REG/SCB/FRAME/MASK/INSN...` 或 `[GUARD]`，复位后 RESET/status，并**保留这次烧录对应的 `.axf + .map`**

E. Camera/UART 回归
   - Camera 进入/退出/再次进入 + cam test
   - 动画/Camera 运行时连续 status/help

F. SDK smoke（R9.4.3）
   - 用 `APP_LVGL_PAGE_CREATE` 新建一个最小页面，创建/删除 page-owned timer，按钮 callback 内 `PageCloseRef()`；无 HardFault/Use-after-free，`status` 中 extRoot/lifecycle/depth/verify/genEx 全 0
   - 页面重复 open/close 至少 1000 次；旧 page/timer handle 不得重新有效，pages_active 最终回 0
   - 用一个 catalog 测试资源执行 `APP_ASSET_CACHE_DEFINE + AppAssets_EnsureView`；首次从 W25Q64 加载成功，后续重复 Ensure 不应增加底层资源读取/错误计数
   - `asset reload`/Factory（仅受控开发构建）后旧 view 必须 stale，新 EnsureView 能按新 generation 重建
   - Production 必须 `APP_ASSETS_BOOT_STORAGE_SELFTEST=0`；开发自检若临时打开，必须在 IWDG start 前通过并最终把 0x7FF000 sector 恢复全 0xFF
   - `status`：LVGL SDK extRoot/lifecycle/depth/verify/genEx=0；W25 owner=idle、reentry/context=0（除非本测试有意注入）；AppAssets storage self-test 无失败；APP-FONT ready=3/3 all=1
   - 用 `AppFonts_Get(APP_FONT_UI_14/18/24)` 建立 label 并重复场景切换；字体热路径不得增加 QSPI read 计数；`asset reload` 后旧 payload stale，新 `AppFonts_Init()` 可重新发布
```

**R9 在以上门禁完成前不得覆盖 R8 的 Board-Qualified 标签。** 若 R9 长稳通过，再把顶部状态签为 `Production Board-Qualified Final R9`。

---

## 0. 接手人注意事项——高性能 LVGL 开发指南（R8 Board-Qualified）

> **R9 Source Candidate 叠加说明：** 普通页面在继续使用标准 LVGL widget/style/event API 的同时，优先用 R9.4.3 的 `AppLVGL` 管理 page/timer/animation owner，用 `AppAssets` 管理 W25Q64 cold→hot 资源；底层 Production Port 的性能合同不变。R9 未真机签字前，本章原 R8 性能证据仍是正式回退基线。
>
> **这一章就是 LVGL 接手人的主要手册。**
> 如果你的任务只是新增页面、控件、动画、图表、图片、状态栏或业务交互，优先只读本章和对应源码注释；
> 不需要先研究 Stage-1~20 的历史性能实验，也不要手工打开任何 Stage/Benchmark/Direct/Ultra 开关。
>
> 本项目的设计目标不是让业务接手人学习一套“项目私有 GUI API”，而是让**标准 LVGL 9.5 API 本身就是默认的高性能路径**。
> R8 已通过最终板级测试；除非本章明确要求，否则不要修改已经验证的底层显示链参数。

### 0.1 接手人注意事项——业务接入要做什么

完整工程已经由 `App_Init()` / `App_Run()` 管理 LCD 与 LVGL 生命周期。新增业务页面时，通常只需要：

```c
#include "lvgl.h"

void MyPage_Create(void)
{
    lv_obj_t *screen = lv_obj_create(NULL);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Hello LVGL");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    lv_screen_load(screen);
}
```

如果把 LCD + LVGL 子系统单独抽到另一个 H743 工程，最短集成固定为：

```c
LCD_Init();

if (!LVGL_Port_Init()) {
    Error_Handler();
}

/* 从这里开始直接使用标准 LVGL API 创建页面。 */
lv_obj_t *label = lv_label_create(lv_screen_active());
lv_label_set_text(label, "Hello");

for (;;) {
    LVGL_Port_Service();
}
```

只要 `LVGL_Port_Init()` 成功，**通用 Production 性能优化已经全部自动生效**。接手人不需要再调用任何“Fast/Optimize/Stage”接口。

---

### 0.2 初始化以后自动获得哪些优化

`LVGL_Port_Init()` 成功后，Port/BSP 自动建立并持续维护以下生产环境链路：

```text
标准 LVGL 9.5 widget/style/event/animation
        ↓
LVGL FULL 渲染模式 + 动画无效区域批处理
        ↓
15 ms animation/display cadence
        ↓
lv_timer_handler deadline gating
        ↓
WT SDRAM 双整屏 RGB565 draw buffer
        ↓
LVGL 9.5 原生 DMA2D fill/image 等绘制任务
        ↓
DMA2D RGB565 -> ST7789 wire-format 整屏 bridge
        ↓
WB SDRAM 双 wire framebuffer / one-deep pipeline
        ↓
SPI EOT 有界 IRQ chaining
        ↓
SPI5 TX DMA：FTH4 + 32-bit packed feed + FIFO FULL + INC4
        ↓
SPI5 80 Mbit/s
        ↓
ST7789
```

普通页面因此天然受益于：

- LVGL 原生 DMA2D 绘制加速；
- 双整屏绘制缓冲；
- WT/WB/NC SDRAM 缓存策略；
- DMA2D 与 SPI5 DMA 的正确所有权切换；
- 15 ms 生产环境刷新节拍；
- 空 `lv_timer_handler()` 调用截止时间门控；
- wire framebuffer 单深度流水线；
- SPI EOT 阶段链式衔接；
- FTH4 + 4× 打包 DMA 供数；
- DWT 超时保护与健康检查；
- LCD 异步状态机推进和错误恢复。

**页面代码不应感知这些细节。** 如果一个普通页面开始出现 `HAL_SPI_*`、DMA2D 寄存器、Cache maintenance、Stage flag 或 framebuffer ownership 代码，通常说明分层已经被破坏。

---

### 0.3 物理性能上限：不要为不可能的 FPS 目标破坏系统

面板为 240×320、RGB565：

```text
240 × 320 × 2 = 153600 byte / full frame
```

SPI5 为 80 Mbit/s，单纯发送一帧像素的理论极限约为：

```text
153600 × 8 / 80,000,000 ≈ 15.36 ms
理论极限 ≈ 65.1 full-screen FPS
```

当前 Production 路径已经实测接近这一物理上限，典型 full-screen Stress 场景约 64.x FPS。

因此：

- full-screen RGB565 场景不要提出 90/120 FPS 之类不符合总线物理带宽的目标；
- 如果页面已经接近 64~65 FPS，不要为了几十微秒再次扫描 SPI FTH、burst、cache 或 prescaler；
- 更值得优化的是**减少页面需要绘制的工作量**、降低复杂图元成本、减少不必要对象更新，而不是继续折腾已经饱和的传输链。

---

### 0.4 业务代码只使用公开接口

普通页面原则上只：

```c
#include "lvgl.h"
```

只有声明大静态图形/容量资源时才额外：

```c
#include "bsp_memory.h"
```

普通业务页面**不要**：

```text
定义 LVGL_PORT_INTERNAL_DIAGNOSTICS
定义 LVGL_DEMO_INTERNAL_DIAGNOSTICS
定义 LCD_INTERNAL_DIAGNOSTICS
include lvgl_benchmark.h
调用 LVGL_Port_Set*() 历史调优接口
调用 LVGL_Demo_SetBenchmark*()
调用 LCD_SetFastSpiChainEnabled()
直接调用 lv_timer_handler()
直接调用 LCD_Service()（standalone R8 中由 LVGL_Port_Service 自动推进）
直接调用 HAL_SPI_Transmit_DMA()
直接配置 DMA2D
直接操作 SPI5/DMA 寄存器
创建第二套 LVGL display/flush callback
直接取得并改写 LCD wire framebuffer
```

这些接口属于 Port/BSP、诊断或历史 A/B 测试层，不属于业务页面 API。

---

### 0.5 推荐的页面结构：Create / Update / Destroy

高性能页面应尽量采用“**创建一次，更新属性，离页时明确释放**”的结构，而不是在每个刷新周期重复创建/删除对象。

推荐：

```c
#include "lvgl.h"

typedef struct {
    lv_obj_t *screen;
    lv_obj_t *value_label;
    lv_obj_t *bar;
} SensorPage;

static SensorPage s_page;

void SensorPage_Create(void)
{
    s_page.screen = lv_obj_create(NULL);

    s_page.value_label = lv_label_create(s_page.screen);
    lv_label_set_text(s_page.value_label, "0.0");

    s_page.bar = lv_bar_create(s_page.screen);
    lv_obj_set_width(s_page.bar, 180);
    lv_bar_set_range(s_page.bar, 0, 100);

    lv_screen_load(s_page.screen);
}

void SensorPage_Update(int value)
{
    /* 只改真正变化的属性，不重新创建控件。 */
    lv_bar_set_value(s_page.bar, value, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_page.value_label, "%d", value);
}

void SensorPage_Destroy(void)
{
    /* 页面自建 timer/animation/外部资源应在对象树删除前先停止，见 0.13。 */
    if (s_page.screen != NULL) {
        lv_obj_delete(s_page.screen);
    }

    s_page.screen = NULL;
    s_page.value_label = NULL;
    s_page.bar = NULL;
}
```

核心原则：

1. UI 对象尽量只创建一次；
2. 数据变化时更新已有对象属性；
3. 不要在主循环中不断 `create -> delete -> create`；
4. 不要为了“刷新”整个页面而反复 `lv_obj_clean()` + 重建对象树；
5. 页面生命周期结束时，先停止页面拥有的异步对象，再删除对象树。

---

### 0.6 主循环与回调：绝对不要阻塞 LVGL

`LVGL_Port_Service()` 是协作式运行时泵。它需要持续得到主循环执行机会。

因此 LVGL 事件、timer、animation 回调中禁止长时间阻塞，例如：

```c
static void button_event_cb(lv_event_t *e)
{
    HAL_Delay(500);          /* 错误：会直接冻结 UI 服务。 */
    while (device_busy()) {} /* 错误：忙等。 */
    ReadSensorBlocking();    /* 如果耗时不可控，同样错误。 */
}
```

推荐使用“发布请求 -> 主循环状态机处理 -> UI 收结果”的方式：

```c
static volatile uint8_t s_start_request;

static void button_event_cb(lv_event_t *e)
{
    (void)e;
    s_start_request = 1U;
}

void Application_Service(void)
{
    if (s_start_request != 0U) {
        s_start_request = 0U;
        /* 在适合的状态机中启动异步外设操作，而不是卡住 LVGL 回调。 */
    }
}
```

经验规则：**LVGL 回调只做短小、确定时间的状态修改。** 文件 IO、摄像头等待、长 DSP 运算、协议等待和大数据搬运都不应在 UI 回调里同步阻塞。

---

### 0.7 ISR 里不要直接调用 LVGL

本项目的 LVGL API 所有权属于裸机主循环。

中断里只应：

- 保存最小状态；
- 增加计数器；
- 发布 flag/mailbox；
- 完成 DMA ownership retirement；
- 尽快退出。

不要在 IRQ 中调用：

```text
lv_label_set_text()
lv_obj_create()
lv_obj_delete()
lv_event_send()
lv_anim_start()
lv_timer_handler()
```

正确思路：

```text
ISR
 ↓
发布“数据已到/状态改变”
 ↓
主循环
 ↓
读取事件
 ↓
调用标准 LVGL API 更新界面
```

这样既避免 LVGL 线程安全问题，也不会让高优先级 IRQ 被复杂绘图代码拖长。

---

### 0.8 不要无意义地高频更新 UI

显示链最终只有约 15 ms 一次的生产节拍。传感器、串口或算法即使每 100 µs 产生一次数据，也不代表 UI 应每 100 µs 改一次控件。

错误：

```c
for (;;) {
    lv_label_set_text_fmt(label, "%lu", sensor_value);
    LVGL_Port_Service();
}
```

如果 `sensor_value` 没变，这种写法仍会反复触发字符串处理和潜在无效区域更新。

推荐：

```c
static uint32_t s_last_value;

void Ui_UpdateValue(uint32_t value)
{
    if (value == s_last_value) {
        return;
    }

    s_last_value = value;
    lv_label_set_text_fmt(label, "%lu", value);
}
```

对于高采样率数据：

- DSP/采集按自己的频率工作；
- UI 只显示最新快照；
- 人眼数值/状态通常 10~30 Hz 已足够；
- 流畅运动/仪表可以根据需要提高到 30~60 Hz；
- 没有视觉收益时不要故意把 UI producer 跑得比显示 cadence 更快。

---

### 0.9 控件和样式的性能优先级

#### 通常很便宜

优先使用：

- 纯色矩形；
- 普通 label；
- button / bar / slider / arc 等标准控件；
- 不透明 RGB565 图片；
- 固定尺寸、固定布局对象；
- 简单边框；
- 少量圆角；
- 标准 `lv_anim_t` 属性动画。

这些是 Production 通用优化重点覆盖的路径。

#### 需要谨慎

以下特性不是“禁止”，但大面积/大量同时使用时要特别留意 CPU 绘制成本：

- 大面积半透明；
- 多层 alpha blending；
- 大半径阴影；
- 渐变；
- 大面积圆角/复杂边框；
- mask；
- 实时缩放、旋转、复杂 transform；
- 每帧变化的大段文字；
- 大量对象同时改变 style；
- 多个覆盖全屏的透明 layer。

如果页面性能不足，应先用测量证明这些图元确实是热点，再优化，而不是先动 SPI/DMA2D 底层参数。

---

### 0.10 图片与图形资源：尽量让运行时少做转换

静态图片推荐原则：

1. **不需要 alpha 的图片优先使用 RGB565/项目已支持的直接格式**；
2. 只有确实需要逐像素透明时才使用 ARGB8888；
3. 不要在每帧动态解码同一张图片；
4. 不要在每帧重复计算固定旋转/缩放结果；
5. 固定重复出现的视觉素材可以在初始化阶段预计算/缓存；
6. 大型 atlas/image/table 放到正确的 SDRAM 语义区，而不是挤片内 SRAM。

Stress Demo 的预旋转 sprite atlas 证明“**把固定计算前移到初始化阶段**”非常有效，但这是一种设计思想，不代表普通页面应该复制 Stress 的私有 Direct/Ultra API。

---

### 0.11 大静态资源怎么放：只表达“用途”，不要手算地址

页面只有在声明大静态资源时才需要：

```c
#include "bsp_memory.h"
```

推荐语义宏：

```c
static uint8_t draw_layer[...] LVGL_MEM_DRAW;
static uint8_t icon_atlas[...] LVGL_MEM_ASSET;
static HistoryItem history[...] LVGL_MEM_CAPACITY;
static uint8_t dma_shared[...] LVGL_MEM_DMA_SHARED;
```

含义：

| 宏 | 实际区域 | 适用场景 |
| --- | --- | --- |
| `LVGL_MEM_DRAW` | 低 8 MiB WT SDRAM | CPU + DMA2D 可能混合写的 draw/layer/图形工作内存 |
| `LVGL_MEM_ASSET` | 中 20 MiB WB SDRAM | atlas/image/table 等构建后主要只读资源 |
| `LVGL_MEM_CAPACITY` | 中 20 MiB WB SDRAM | 历史数据、大状态、命令表等容量型 CPU 数据 |
| `LVGL_MEM_DMA_SHARED` | 顶部 4 MiB NC SDRAM | DMA1/2 与 CPU 长期共享的数据 |

禁止：

```text
手写 0xCxxxxxxx SDRAM 地址
随意把大 atlas/framebuffer 搬进 AXI SRAM/DTCM
为了“保险”对所有 SDRAM 数据无脑 Clean/Invalidate D-Cache
把 DMA1/2 缓冲放进 DTCM
把 BDMA 缓冲直接放 FMC SDRAM
```

页面接手人只表达内存意图，MPU、scatter、cache ownership 由平台层负责。

---

### 0.12 动画：先使用标准 `lv_anim_t`

普通业务动画直接用标准 LVGL：

```c
static void anim_set_x(void *obj, int32_t value)
{
    lv_obj_set_x((lv_obj_t *)obj, value);
}

void StartAnimation(lv_obj_t *obj)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, anim_set_x);
    lv_anim_set_values(&a, 0, 120);
    lv_anim_set_duration(&a, 500);
    lv_anim_start(&a);
}
```

不要因为看到历史文档里的 `Ultra` 就认为普通动画需要专用 API。

**exact-363 Ultra animation worker 是 Stress scene 8 的固定合同优化**，只有 363 条动画结构、回调、repeat/reverse 等条件全部满足才安全。普通页面自动使用 stock LVGL animation engine，并仍然享受 15 ms cadence、invalidation batching 和显示链优化。

---

### 0.13 页面销毁时先处理异步生命周期

R2 曾经修复过一个真实的 allocator corruption：对象树被 clean/delete 时，仍有 Demo animation 保存着对子对象的引用。

因此任何复杂页面都应遵守：

```text
停止/删除页面自建 timer
        ↓
停止/删除仍引用页面对象的 animation
        ↓
停止外设/异步回调向页面发布数据
        ↓
解除外部对象指针
        ↓
最后 delete/clean LVGL 对象树
```

典型原则：

- `lv_timer_t *` 由谁创建，谁负责离页前删除；
- animation 的 `var` 指向页面对象时，确保对象销毁前动画已经结束或删除；
- 外部回调保存了 `lv_obj_t *` 时，页面销毁时必须解除；
- 不要删除对象后还让 UART/Camera/DSP callback 再访问这个对象；
- 不要把 `lv_obj_clean()` 当作“无需生命周期管理的万能重置”。

这条规则属于 correctness，同时也能避免长时间运行后的随机性能下降或 heap 损坏。

---

### 0.14 什么时候应该用 timer，什么时候不应该

适合 `lv_timer_t`：

- 10~100 ms 级 UI 状态刷新；
- 检查主循环已经准备好的数据快照；
- 小量、固定时间的界面状态维护。

不适合把下面的工作塞进 LVGL timer：

- 等待摄像头一帧；
- 大 FFT；
- 长时间 memcpy/格式转换；
- 阻塞 UART/传感器协议；
- 文件系统或网络阻塞；
- 大量对象反复创建/销毁。

LVGL timer 的回调仍运行在同一个 cooperative UI 上下文。它不是后台线程。

---

### 0.15 图表/实时数据页面的推荐模式

对于高采样率波形：

```text
ADC / UART / Camera / DSP 高频生产
        ↓
独立 ring / mailbox / latest snapshot
        ↓
UI 每 15~50 ms 取一次最新数据
        ↓
更新 chart/label/indicator
```

推荐：

- 数据采集与 UI 刷新解耦；
- UI 不必显示每一个原始样本；
- 一次 UI tick 批量提交本周期需要的点；
- 固定容量 ring/数组尽量重复使用；
- 不要每帧 malloc/free 大块数据；
- 不要在 chart 更新函数中同步等 DMA 或算法结果。

如果波形本身成为页面热点，先测量是“数据准备慢”还是“LVGL draw 慢”，再决定优化位置。

---

### 0.16 避免大范围无效化

LVGL 会根据属性变化产生 invalidation。业务代码应尽量让“变化范围”接近真正需要重绘的区域。

不要为了保证画面更新而习惯性：

```c
lv_obj_invalidate(lv_screen_active());
```

更不要每个主循环无条件全屏 invalidate。

正确做法通常只是调用对应标准 setter：

```c
lv_label_set_text(label, text);
lv_bar_set_value(bar, value, LV_ANIM_OFF);
lv_obj_set_x(obj, x);
```

LVGL 会自己标记需要重绘的区域。

Production Port 已经对 FULL 动画场景做 invalidation batching；业务层不要再另外建立一套“手工全屏脏区系统”。

---

### 0.17 不要过早创建自定义 framebuffer renderer

普通页面优先使用标准 LVGL 控件和 `lv_canvas`/image 等公开能力。

只有同时满足下面条件，才考虑开发专用 compositor/fast path：

1. 页面结构长期固定；
2. 普通 LVGL 已经过正确实现；
3. 已有可重复 profiler/benchmark 证明瓶颈在某个固定绘制合同；
4. 页面有明确的 fallback；
5. 能建立严格的对象数量、格式、坐标、动画、生命周期 contract；
6. 修改后能重新通过 normal scene、错误恢复和长时间稳定性回归。

Stress scene 8 的 Direct-RGB565 / exact-363 Ultra 就属于这种**固定合同专项优化**。

它们不是业务页面模板。

---

### 0.18 性能问题出现时的正确排查顺序

如果新页面觉得“慢”，按照下面顺序排查：

#### 第一步：确认 Production 基线仍健康

```text
status
```

正常至少应看到：

```text
LVGL PROD ready=1
health=0x00000000
portHealth=0x00000000
generic stock/inv/gate/timer/wire/spi/feed/dwt=1/1/1/15/1/1/1/1
```

如果这些不是健康状态，先修平台状态，**不要优化页面**。

#### 第二步：看页面是不是在做不必要工作

检查：

- 是否每循环更新相同文字；
- 是否每帧创建/删除对象；
- 是否无条件全屏 invalidate；
- 是否存在大面积 alpha/shadow/gradient；
- 是否实时旋转/缩放大量图片；
- 是否在 UI callback 中做阻塞工作；
- 是否 producer 更新频率远高于显示频率；
- 是否把大量数据搬进错误的内存区。

#### 第三步：区分 CPU renderer 与 SPI transport

当前 SPI full-frame 已经接近物理线速。

如果像素 wire 时间仍约 15.4 ms 左右，而 FPS 下降，问题通常在：

- 页面 draw workload；
- animation/layout；
- 文本/样式；
- 大面积 blend；
- 业务回调阻塞；
- 对象 churn。

不要直接把结论归咎于 SPI。

#### 第四步：只在有证据时进入诊断/benchmark 层

内部 benchmark 和 Stage tuning 是底层接手人使用的工具，不是页面开发 API。

接手人不要为了测试某个页面临时开启历史 Stage flag，因为这样很容易让测试环境和真实 Production 环境不一致。

---

### 0.19 新页面代码评审清单

提交 LVGL 页面前逐项确认：

- [ ] 页面文件主要只 include `lvgl.h`；
- [ ] 大静态资源才 include `bsp_memory.h`；
- [ ] 没有定义 internal diagnostics 宏；
- [ ] 没有直接操作 SPI/DMA/DMA2D/Cache；
- [ ] 没有第二个 display/flush callback；
- [ ] 没有直接调用 `lv_timer_handler()`；
- [ ] standalone 没有重复调用 `LCD_Service()`；
- [ ] 对象尽量 create once / update many；
- [ ] 没有每循环无条件更新相同属性；
- [ ] 没有每循环全屏 invalidate；
- [ ] LVGL callback 中没有 `HAL_Delay()`、忙等或长算法；
- [ ] IRQ 不直接调用 LVGL；
- [ ] 高速数据 producer 与 UI 刷新解耦；
- [ ] 大资源使用 `LVGL_MEM_*` 语义宏；
- [ ] 页面拥有的 timer/animation/外部 callback 在销毁前停止；
- [ ] 使用透明/阴影/旋转/缩放等高成本效果时有实际视觉需求；
- [ ] 性能不足时先测量页面 workload，不先修改 80 Mbit/s/FTH4/15 ms；
- [ ] `status` 中 Production health 仍为 0。

只要以上规则成立，接手人通常无需了解底层 Stage 历史，就可以稳定获得本项目已经验证的 LVGL 性能收益。

---

### 0.20 绝对禁止“为了优化”擅自修改的发布合同

以下参数/架构已经过真机验证，普通页面开发不得自行调整：

```text
CPU                480 MHz
HCLK               240 MHz
FMC kernel         280 MHz
SDRAM              ≈140 MHz
SPI45 kernel       160 MHz
SPI5               80 Mbit/s
SPI5 FTH           FTH4
SPI TX DMA          32-bit packed / FIFO FULL / INC4
LVGL cadence        15 ms
LVGL draw memory    WT SDRAM
LCD wire framebuffer WB SDRAM
DMA shared memory   NC SDRAM
DMA2D owner         LVGL render 与 LCD bridge 分时互斥
LCD pipeline        dual wire framebuffer / one-deep
SPI chaining        EOT bounded IRQ chaining
```

禁止把“数据手册默认值”或“别的开发板经验”直接覆盖这里的**本板实测合同**。

如果底层接手人确实要改变任何一项，必须：

1. 先建立明确假设；
2. 做 A/B；
3. 保留正确性 fallback；
4. 比较真实 presented FPS，不只看 CPU 时间；
5. 检查 error/health/ownership；
6. 重新跑 normal scene 8；
7. 更新本 Markdown 与源码注释；
8. 真机签字以后才能成为新 Production baseline。

---

### 0.21 接手人注意事项——最终原则

请记住以下五句话：

1. **初始化成功以后，标准 LVGL API 就是默认高性能 API。**
2. **页面开发只关心 widget/style/event/animation，不关心 SPI/DMA/Cache。**
3. **减少无意义的 UI 工作，比再次调已经接近物理极限的 SPI 更有效。**
4. **所有异步生命周期必须在删除对象之前收干净。**
5. **只有 profiler 证明普通 LVGL 无法满足固定场景时，才开发专用 fast path。**

做到这些，后续接手人可以把本项目当作一个已经完成底层性能工程的 LVGL 平台，而不是每新增一个页面都重新做一次 MCU 图形驱动优化。

---

## 1. 项目目标与固定工具链

- MCU：**STM32H743XIH6**。
- 配置/生成：**STM32CubeMX**。
- IDE/编译链接：**Keil MDK，ArmClang V6.24**。
- CMSIS：Pack `CMSIS 6.3.0`，CORE component `6.2.0`。
- CMSIS-DSP：**1.17.1 / Source**。
- STM32H7 Device Pack：**Keil STM32H7xx_DFP 4.1.3**。
- LVGL：**9.5.0**。
- LCD 控制器：**ST7789 / SPI5 TX DMA**，支持 240×240 和 240×320 面板。
- 图形硬件加速：**DMA2D / Chrom-ART** 已在权威 `.ioc` 中启用；Stage-2 起同时用于 LVGL 9.5 原生 fill/image 等 draw task 与最终标准 RGB565 -> ST7789 线序整屏 bridge，Stage-20 RC2 继续沿用同一阶段互斥 ownership。
- Camera：**OV2640 / DCMI + DMA**。
- 外部 SDRAM：**32 MiB，FMC**。

### 1.1 绝对不要重新引入的东西

除非项目所有者明确改变要求，否则禁止：

1. `.bat`、`.py`、`.cmd`、PowerShell 等生成后 patch/sync/verifier 脚本；
2. `.extSettings`；
3. 第二套“长期 Keil 主工程”；
4. 为了同步 CubeMX/Keil 而建立第三套工程管理机制；
5. 为每个 SDRAM 变量手工计算绝对地址或偏移；
6. 把 CubeMX 生成文件中 `USER CODE` 区以外的修改当成长期合同；
7. 看到 CubeMX/数据手册警告就擅自降低当前板级实测超频参数。

项目只允许 **CubeMX + Keil** 两个工具负责工程生命周期。

---

## 2. 最小源码归档合同

长期归档/交给其他接手人的 ZIP 应尽量只包含不可再生或人工维护内容。

当前推荐结构：

```text
PROJECT_DEVELOPMENT_REQUIREMENTS.md
STM32H743XIH_fixed.ioc
STM32H743XIH6_FK743.sct

MDK-ARM/
  STM32H743XIH_fixed.uvprojx
  STM32H743XIH_fixed.uvoptx

Core/
  Inc/
    quadspi.h                 # CubeMX 可再生；R9 为固定 QSPI ownership 同时随包保存
  Src/
    main.c
    fmc.c
    quadspi.c                 # CubeMX 可再生；禁止在其中塞业务逻辑

App/
  app.c
  app.h
  cube_demo.c
  cube_demo.h
  dsp_demo.c
  dsp_demo.h
  LVGL/
    lvgl_port.c
    lvgl_port.h
    lvgl_demo.c
    lvgl_demo.h
    lvgl_benchmark.c
    lvgl_benchmark.h

BSP/
  Memory/...
  UART/...
  Display/...
  Camera/...
  Diagnostics/...
  Storage/...

Assets/
  Legacy/
    W25Q64_ASSETS_R9_HAS1_FONT_ONLY.bin  # 仅历史兼容；当前 HAS2 量产资源通过 factory 自动生成/首刷
```

### 2.1 故意不打包的内容

以下内容缺失是**设计行为，不是工程损坏**：

- `Drivers/`
- 除包内显式保存的 `main.c`、`fmc.c`、`quadspi.c/.h` 以外的 CubeMX `Core/` 生成文件（例如 DMA2D 的 `dma2d.c/.h`）
- `startup_stm32h743xx.s`
- `RTE/`
- Keil build 输出目录、`.axf/.map/.o`
- CubeMX 临时/生成辅助文件

这些内容应由指定版本的 CubeMX/Keil/Pack 在本机恢复。

---

## 3. 从精简包恢复完整可编译工程

因为项目所有者明确不要 `.extSettings` 和同步脚本，**CubeMX Generate 可能覆盖定制的 Keil 工程设置**。这是当前选择的明确取舍。

推荐恢复顺序：

1. 解压精简包。
2. 先备份/保留包内这两个**权威 Keil 文件**：
   - `MDK-ARM/STM32H743XIH_fixed.uvprojx`
   - `MDK-ARM/STM32H743XIH_fixed.uvoptx`
3. 用 CubeMX 打开 `STM32H743XIH_fixed.ioc`。
4. Generate Code，恢复 `Core/Inc`、其他 `Core/Src`、`Drivers`、startup 等生成物；当前权威 `.ioc` 已启用 DMA2D、QUADSPI 与 IWDG1，生成结果必须包含 `dma2d.c/.h`、`quadspi.c/.h`、`iwdg.c/.h`；生成的 `main()` 必须在 `App_Init()` 前调用 `MX_DMA2D_Init()` 与 `MX_QUADSPI_Init()`，但 **不得自动调用 `MX_IWDG1_Init()`**（IWDG 由 `FaultDiag_WatchdogStart()` 在 App 慢启动完成后调用）；HAL 配置必须启用 QSPI 与 IWDG module。
5. 如果 CubeMX 覆盖了 `MDK-ARM` 工程设置，**把精简包中保存的同名 uvprojx/uvoptx 覆盖回来**。
6. 安装/恢复本文第 1 节指定的 Keil Packs；让 Keil RTE 重新生成需要的 RTE 实例。
7. 打开唯一的 `MDK-ARM/STM32H743XIH_fixed.uvprojx`。
8. 执行 **Rebuild All**，不要只做增量编译。

### 3.1 不允许的“方便化”方案

不要因为第 5 步需要恢复两个文件，就重新创造 BAT/Python、`.extSettings` 或第二个 Keil 工程。当前项目刻意选择“**精简归档 + 必要时恢复唯一 Keil 工程文件**”。

---

## 4. Keil 工程配置合同

唯一 Target：`STM32H743XIH_fixed`。

当前关键配置：

- ArmClang：**V6.24**。
- LTO：开启。
- Misc Controls：`-mno-unaligned-access`。
- 必须保留 defines：
  - `USE_PWR_LDO_SUPPLY`
  - `USE_HAL_DRIVER`
  - `STM32H743xx`
  - `ARM_MATH_CM7`
  - `ARM_MATH_LOOPUNROLL`
  - `DATA_IN_D2_SRAM`
- 必须保留 App/BSP Include Paths。
- 必须使用自定义 scatter：`../STM32H743XIH6_FK743.sct`。
- App/BSP 的全部人工维护 `.c` 文件必须各自只加入工程一次。

`DATA_IN_D2_SRAM` 的目的：让 CubeMX/CMSIS 标准 `SystemInit()` 在 C runtime 使用 D2 SRAM section 前打开对应 SRAM 时钟；不要再 patch `system_stm32h7xx.c`。

---

## 5. 超频/时钟合同：禁止擅自降频

以下参数是项目所有者经过多次实板尝试得到的**板级实测超频配置**，不是待修复警告：

- CPU/SYSCLK：**480 MHz**。
- HCLK：**240 MHz**。
- FMC kernel：**280 MHz**。
- SDRAM SDCLK：约 **140 MHz**（FMC clock / 2）。
- SDRAM：CAS3、BL2、RPIPE1。
- 当前 refresh：**1074**（由现有初始化代码/项目日志定义）。
- SPI45 kernel：**160 MHz**。
- SPI5：8-bit TX-only，prescaler `/2`，实际串行位率 **80 Mbit/s**。这是项目所有者长期实板验证稳定的板级超频合同，**不得擅自回退到旧版 60 Mbit/s**。

### 5.1 接手人注意事项——行为要求

- 不得仅因为官方额定频率、CubeMX 红色提示或“通常建议值”自动改低。
- 如果发现真实数据错误、刷新失败、温度/电压边界问题，应先提供**可复现证据**，再讨论是否改变超频配置。
- 如果更换 PCB、SDRAM 型号、供电或主时钟，再重新做板级稳定性验证。

---

## 6. 内存总原则：容量数据外放，控制状态内留

### 6.1 固定内存属性区域

这些是 MPU/scatter 的**区域边界**，不是变量绝对地址：

| 区域 | 地址/容量 | 属性/用途 |
|---|---:|---|
| ITCM | `0x00000000`, 64 KiB | 显式热点代码 |
| DTCM | `0x20000000`, 128 KiB | STACK/HEAP、未来显式小型热点数据 |
| AXI SRAM | `0x24000000`, 512 KiB | 普通 `.data/.bss`、HAL/ISR/控制状态 |
| SRAM1 | `0x30000000`, 128 KiB | 显式 D2 数据 |
| SRAM2 | `0x30020000`, 128 KiB | 显式 D2 数据 |
| SRAM3 | `0x30040000`, 32 KiB | 显式 D2 数据 |
| SRAM4 | `0x38000000`, 64 KiB | MPU Non-cache，优先 BDMA |
| **LVGL/DMA2D WT SDRAM** | `0xC0000000`, **8 MiB** | LVGL draw/layer/allocator；Normal Write-Through、non-bufferable、non-shareable |
| **Runtime WB SDRAM** | `0xC0800000`, **20 MiB** | LCD framebuffer、DSP/CPU 容量型数据；Normal Write-Back |
| **Non-cache SDRAM** | `0xC1C00000`, **4 MiB** | Camera/UART 等长期 DMA 共享缓冲 |

8 MiB WT + 20 MiB WB + 4 MiB Non-cache = 完整 **32 MiB SDRAM**。三段必须在 `.ioc` MPU、scatter 和 `bsp_memory.h` 中保持同步。

Stage-2 为 LVGL 原生 DMA2D 新增的 8 MiB WT 区是**外部 SDRAM 的 cache policy 切分**，不是新增片内 SRAM 占用。其目的不是“所有 DMA 都用 WT”，而是解决同一 LVGL layer 中 CPU 软件 renderer 与 DMA2D 局部写入混合时的 cache-line ownership：CPU store 通过 WT 立即到达 SDRAM，DMA2D 完成后的局部 invalidate 不会把相邻尚未 write-back 的 CPU dirty line 直接丢掉。DMA2D 写后 CPU 若要读取，仍须按 draw unit 的合同 invalidate。

### 6.1.1 DSP/算法实时性例外：当前放 SDRAM 不是永久合同

“容量数据外放”是当前阶段的默认**容量策略**，不是以后所有 DSP 数据都必须留在 SDRAM 的硬规则。

当前 `dsp_demo.c` 的 FFT/FIR/biquad/Hann/相关等工作数组放在 Cached SDRAM，是因为当前演示对实时性要求不高、优先保持片内 SRAM 余量；**这只是现阶段取舍**。如果未来加入高速 ADC/音频/控制闭环、固定 deadline 或更高吞吐 DSP，必须重新做 cycle/cache/memory 实测，并允许甚至优先：

- 把极低延迟的小型热点工作集/状态迁到 **DTCM**；
- 把 CPU 与 DMA 都需要访问、且容量可控的热点块放 **AXI SRAM / D2 SRAM**，同时遵守 cache/ownership；
- 把确定的热点 kernel 代码放 **ITCM**；
- 大历史数据/长帧仍保留 SDRAM，但采用 **分块、双缓冲、流水化**，避免每个实时 deadline 都随机访问大 SDRAM；
- 以 DWT cycle、真实采样周期、cache miss、DMA 争用和端到端 deadline 为证据决定迁移，而不是把“当前在 SDRAM”理解成架构永久要求。

结论：**DSP 内存位置由未来实时性目标驱动；当前 SDRAM 放置可随性能目标调整。**

### 6.2 **禁止为变量手算 SDRAM 地址**

变量只标记“属于哪类 section”，具体地址由 linker 自动排列：

```c
static uint8_t cpu_big_buffer[...] MEM_SDRAM_CACHED;
static uint8_t dma_buffer[...]     MEM_SDRAM_DMA;
```

不要写：

```c
#define MY_BUFFER ((uint8_t *)0xC0123456)   // 禁止这种工程管理方式
```

只有 MPU/scatter 的**区域基址**是固定合同。

### 6.3 SDRAM 是 `UNINIT`

FMC 在 `main()` 之后才初始化，因此 SDRAM execution regions 必须保持 `UNINIT`。

含义：

- linker 仍自动分配地址；
- C runtime 不会在进入 `main()` 前清零/拷贝 SDRAM 对象；
- 放入 SDRAM 的对象不得依赖普通 C 启动零初始化；
- 必须在 `MX_FMC_Init()` 后显式建立内容/状态；
- 不要给 `MEM_SDRAM_CACHED/MEM_SDRAM_DMA` 静态对象使用需要启动拷贝的非零初始化器。

---

## 7. 当前 SDRAM 大缓存/缓冲清单与放置合同

当前项目的**容量型大缓存/大缓冲仍然基本都在外部 SDRAM**；Stage-2 只是把低 28 MiB 可缓存 SDRAM进一步按用途拆成 8 MiB WT + 20 MiB WB，没有把大对象搬回片内 SRAM。片内 SRAM 继续保留控制状态和未来其它功能/实时热点余量。

### 7.1 LVGL/DMA2D Write-Through SDRAM（8 MiB）

| 对象 | 当前容量（240×320 默认屏） | 说明 |
|---|---:|---|
| LVGL 双 full-screen draw buffer | `2 × 240 × 320 × 2 = 307,200 B` | 标准 RGB565、FULL render；CPU SW 与原生 DMA2D 混合绘制 |
| LVGL 额外动态 heap | **4 MiB** | `lvgl_port.c` 静态数组，按 TLSF 单-pool 上限自动切片 |
| LVGL builtin `work_mem_int` | 当前约 **128 KiB**（以 RTE 配置为准） | scatter 捕获 `.bss.lv_mem_init.work_mem_int*` 到 WT 区 |
| LVGL 动态对象 / animation / layer buffer | 来自上述 allocator | dynamic layer 可能成为 DMA2D 目标，因此 allocator pool 同样放 WT |

240×240 面板时 LVGL 双整屏 draw buffer 自动变为 `230,400 B`；业务代码不得手写第二套尺寸。

**为什么 allocator 也放 WT：** LVGL 9.5 运行时产生的临时 layer/image buffer 来自 LVGL allocator，不能仅把两块主 draw buffer 设成 WT、却让动态 layer 仍落在普通 WB pool；否则 native DMA2D 对动态 layer 的局部写入又会重新进入同一个 cache ownership 风险。Stage-2 第一版因此采用“LVGL DMA2D 可写内存统一 WT”的正确性优先策略。实板 A/B benchmark 若证明 allocator/churn 的 WT 写开销成为新瓶颈，后续可再研究更细粒度的专用 layer pool，但不能先牺牲正确性。

### 7.2 普通 Write-Back Cached SDRAM（20 MiB）

| 对象 | 当前容量（240×320 默认屏） | 说明 |
|---|---:|---|
| LCD BSP 双 framebuffer | `2 × 240 × 320 × 2 = 307,200 B` | ST7789 wire-order；DMA2D full-frame bridge 的目标，随后 SPI5 DMA 读取 |
| DSP 演示工作数组合计 | **7,500 B ≈ 7.3 KiB** | 当前非强实时阶段性放置；未来 deadline 驱动可迁片内热点区 |
| UART CPU-only printf/line scratch | `512 B + 256 B` | CPU-only，不与 DMA 共享 |
| App UART command scratch | `96 B` | 小型容量对象 |
| App LCD/Camera test state | 小型结构体 | 非 ISR 高频关键状态 |

LCD framebuffer 保持 WB 是为了 CPU 原生页面/DSP/Camera 辅助绘制时有较好的写性能。DMA2D bridge 写它之前严格执行 clean+invalidate 所有权交接；bridge 完成后 RAM 为权威副本，SPI5 DMA 直接读取，不重复整帧 clean。

### 7.3 Non-cache SDRAM（4 MiB）

| 对象 | 当前容量 | 说明 |
|---|---:|---|
| OV2640 Camera frame ring | **307,200 B** | `2 × 320 × 240 × 2` 最大双帧 backing store；DCMI DMA 直接写 |
| UART TX software ring | **16 KiB** | UART DMA owner=BSP_UART |
| UART TX DMA staging | **1 KiB** | Non-cache DMA staging |
| UART RX software ring | **8 KiB** | UART DMA owner=BSP_UART |
| UART RX DMA landing | **2 KiB** | circular RX DMA landing |
| LCD command/window DMA buffer | `1 B + 8 B` | 很小，但 SPI DMA 共享所以保持 NC |

UART 的 NC SDRAM 合计约 **27 KiB**；Camera ring 是当前 NC SDRAM 中最大的固定对象。

### 7.4 必须优先留片内 SRAM

- `lv_global`；
- LVGL allocator/timer/display 的核心控制状态；
- HAL handles；
- ISR mailbox/状态机的小型高频控制变量；
- Camera 描述符/ownership/序号等 ISR 高频状态；
- Fault 诊断记录和异常关键状态；
- 未来被真实 deadline 证明需要更低延迟的 DSP 热点小工作集。

**不要再把 `lv_global` 搬到 SDRAM。** LVGL 的大内存迁 heap/buffer，不迁核心控制“大脑”。

### 7.5 片内 SRAM/TCM 预留是长期容量合同

项目所有者明确把**外部 SDRAM 视为容量资源，可按需要大胆用于图形缓存、预计算帧、大数组、历史数据和中间结果；片内 SRAM/TCM 则是刻意保留资源，能不用就不用、尽量不用。** 后续新增代码遵守：

- 新增 framebuffer、历史数据、大数组、大 ring、大 heap、模型/查表、sprite atlas、预计算旋转帧等**容量型对象默认放 SDRAM**，不能因为 AXI/D2/DTCM“现在看起来很空”就顺手塞进去；
- 对容量而言不需要吝啬 SDRAM，但仍必须选择正确的 WT/WB/NC 区并考虑 FMC/AXI 带宽、Cache ownership 和 DMA 可达性；“SDRAM 随便用”不等于可以忽略总线竞争或 cache 合同；
- 小型 HAL/ISR/ownership/control 状态继续留片内，这是低延迟控制数据；不要为了追求“SRAM 使用数字为 0”把几十/几百字节控制状态反向迁到 SDRAM；
- 任何新增的显式 `MEM_DTCM` / `MEM_AXISRAM` / `MEM_SRAM1..4` 大对象，或第三方库导致 `.data/.bss` 明显增长，都必须先用 `.map` 量化占用；如果不是硬实时/硬件可达性刚需，就迁到 SDRAM；
- 只有明确的实时 deadline、DMA 总线可达性或硬件约束证明必须使用片内 SRAM 时，才使用这部分预留，并在修改说明中写清“占哪块、多少字节、为什么”；
- 图形优化优先采用 **SDRAM 预计算/缓存换 M7 CPU 时间**，而不是拿大块 AXI/DTCM 做图形 cache；
- 每次结构性修改后比较 `.map` 中 AXI/DTCM/D2/SRAM4 的 used/free 变化，防止第三方库或新页面静默吃掉预留空间。

## 8. LVGL 9.5.0 内存与初始化合同

### 8.1 已有实板基线与 Stage-2 新状态

Stage-1（原生 DMA2D draw 尚未开启、仅 full-frame wire bridge）已由项目所有者实板跑通。60 s Stress Mixer 基线：

```text
frames=170 fps avg/min/max=2.8/2.2/3.3 PASS=1
handler calls=170 avg=312731us max=397386us handlerCPU=88.0%
DMA2D bridge calls=170 avg/max=2059/2060us
heap free 4243084 -> 4243152 min=4243080 big 127480 -> 127480
rebuilds=28 churn avg/max=149856/150590us integrityFail=0
```

这个基线已经证明 Stage-1 的 **80 Mbit/s SPI5 + SDRAM + Cache + DMA2D wire bridge** 稳定；同时也明确显示真正瓶颈是 LVGL 软件 renderer（约 313 ms/handler），不是约 2.06 ms 的整屏 bridge。Stage-2 的 A/B 目标就是在同一个 146 objects / 363 animations Stress Mixer 下让可加速的 fill/image/blend 进入 LVGL 原生 DMA2D，观察 handler avg/max、handlerCPU 和 FPS 的变化。

Stage-2 修改后，旧日志中的 `probe=0xC000...` / `extra=0xC00...` 仍可能处于同一低地址范围，但该范围的 MPU 属性已从普通 WB 改成 **8 MiB WT**；因此不能再把旧日志文字“cached-SDRAM”直接解释成当前的 WB 区。新的启动/`status` 应确认：

- `LVGL_PORT_INIT_OK`；
- probe、extra heap、两块 draw buffer 均位于 `0xC0000000..0xC07FFFFF` WT 区；
- RTE 启用了 `LVGL9 / Acceleration / GPU STM32-DMA2D`；
- `LV_USE_DRAW_DMA2D=1` 且 `LV_USE_DRAW_DMA2D_INTERRUPT=0`；
- benchmark 的 `native handler-hit` 大于 0、`err/busy=0/0`，以实机证明确实发生 native DMA2D draw。

### 8.2 为什么 4 MiB 不是一个单独 pool

LVGL 9.5 builtin TLSF 单个 `lv_mem_add_pool()` 的可接受尺寸受当前编译期 `LV_MEM_SIZE + LV_MEM_POOL_EXPAND_SIZE` 限制。

`lvgl_port.c` 会：

1. 读取当前 RTE 编译配置；
2. 留 4 KiB margin；
3. 自动把固定 4 MiB SDRAM heap 切成多个合法子 pool；
4. 完全使用 C 数组索引推进，不使用绝对 SDRAM 地址。

不要重新改成“1×4 MiB”或“8×512 KiB”并假设一定能注册成功。

### 8.3 单次 >124 KiB 动态对象

总 heap 有 4 MiB 以上，不代表单个 `lv_malloc()` 可以拿到 4 MiB 连续块。

如果以后 LVGL 需要动态创建 >124 KiB 的 canvas/image buffer：

- 调整 Keil RTE 中的 `LV_MEM_SIZE` / `LV_MEM_POOL_EXPAND_SIZE`（或所用 allocator 配置）；
- Rebuild All；
- 重新检查启动日志中的 `lim/chunk`、`pools`、`big`；
- 不要用手工绝对地址绕过 allocator。

LCD/LVGL 当前的整屏 draw framebuffer 是静态 SDRAM 数组，不受这个动态单块上限影响。

### 8.4 LVGL 初始化 stage

`LVGL_PortInitStatus` 当前含义：

- `0`：未执行。
- `1`：成功。
- `2`：核心 heap/allocator 校验失败。
- `3`：小额 probe allocation 失败。
- `4`：最大连续块过小。
- `5`：display 创建失败。
- `6`：保留历史诊断编号；当前 port 不再创建 Demo UI。
- `7`：LCD BSP 尚未成功初始化。
- `8`：4 MiB extra heap 未按当前 TLSF 单-pool 上限完整注册；部分成功也必须判失败。
- `9`：**Stage-2 WT memory policy 不成立**。除了检查 draw buffers/extra heap/builtin allocator probe 地址，port 还会直接读取 MPU Region3 硬件寄存器；低 8 MiB 没有真实生成成 WT 时立即拒绝启动 native DMA2D。

`lvgl` 串口命令只能在 LVGL 真正初始化成功后进入页面；失败必须打印 stage/heap 信息，不允许“假切页”。LCD 尚未 ready（stage=7）发生在 `lv_init()` 前，可以以后重试；一旦已经调用 `lv_init()` 后再出现 allocator/display 初始化失败，当前 port 把失败视为 sticky failure，不得在同一运行周期直接重复 `lv_init()`。

### 8.5 显示颜色 / DMA2D Stage-2 原生绘制合同

LVGL display 固定使用 **`LV_COLOR_FORMAT_RGB565`（标准 RGB565）**。不要改回 `RGB565_SWAPPED`：LVGL 9.5 原生 STM32 DMA2D draw unit支持标准 RGB565 输出，而 ST7789 的线序转换继续由最终 full-frame bridge 完成。

Stage-2 真实数据链：

```text
LVGL object/layout/animation
  -> software renderer + LVGL 9.5 native STM32-DMA2D draw unit（分任务）
  -> 2 × full-screen standard-RGB565 draw buffer / dynamic layer（8 MiB WT SDRAM）
  -> LCD BSP / DMA2D M2M_PFC + output byte swap（同步 full-frame bridge）
  -> 2 × ST7789 wire-order framebuffer（20 MiB WB SDRAM，复用既有 LCD 双缓冲）
  -> SPI5 TX DMA @ 80 Mbit/s
  -> ST7789
```

#### 8.5.1 原生 DMA2D 能/不能接管的任务

LVGL 9.5 原生 STM32 DMA2D draw unit只接受它明确支持的 task。典型可加速任务包括无圆角/无渐变的 fill，以及满足格式、无旋转/缩放/倾斜/平铺/重着色等限制的简单 variable image/blend；复杂圆角、shadow、文字、transform rotation、对象树/layout/style/animation state 等仍由软件 renderer/M7 处理。

因此 Stage-2 的成功标准不是“所有 LVGL 绘制都变 DMA2D”，而是：**符合条件的像素任务被硬件卸载，软件复杂绘制继续正确工作，整条链无花屏/Cache corruption/owner 冲突。**

#### 8.5.2 为什么引入 8 MiB Write-Through LVGL 区

LVGL 9.5 native DMA2D 在 DMA2D 写完局部目标区域后会 invalidate 对应 D-Cache 范围。如果目标是普通 Write-Back SDRAM，而同一 32-byte cache line 的相邻像素刚被 CPU 软件 renderer 修改但尚未 write-back，局部 invalidate 可能直接丢掉这些 CPU dirty bytes。

因此 Stage-2 不再让 native DMA2D 对普通 WB draw/layer buffer 做局部混合写，而是用 `.ioc` MPU Region3 在整个 32 MiB SDRAM Region0 之上覆盖低 8 MiB：

- Base `0xC0000000`；
- Size `8 MiB`；
- Normal memory，TEX=0；
- Cacheable；
- **Not Bufferable** => Write-Through/no-write-allocate 类属性；
- **Not Shareable**；
- XN；
- Region3 优先级高于 whole-SDRAM Region0。

所有可能成为 LVGL native DMA2D 目标的主 draw buffer / dynamic layer / allocator pool 都放进这一区。CPU 软件 store 会同步到 SDRAM，不依赖“未来某次 clean 才到 RAM”；DMA2D 写完后 invalidate 仍负责让 CPU 后续读取看到 RAM 新值。

**禁止为了省事把整个 SDRAM 设 Non-cache。** 普通大数据/LCD framebuffer继续用 20 MiB WB 区，Camera/UART DMA 继续用顶部 4 MiB NC 区。

#### 8.5.3 DMA2D 分时共享与最终 wire bridge

DMA2D 不再是“LCD BSP 唯一使用者”，而是显示链的**阶段互斥共享外设**：

1. render 阶段：LVGL 9.5 native draw unit同步使用 DMA2D；`LV_USE_DRAW_DMA2D_INTERRUPT=0`，项目仍为 LV_OS_NONE/裸机；LVGL 9.5 init 上游会无条件 enable DMA2D NVIC，因此本 port 在 `lv_init()` 后明确 `NVIC_DisableIRQ/ClearPendingIRQ`，把硬件状态收敛回 polling 合同；
2. `lv_timer_handler()` 返回前，当前 native draw 必须完成；
3. port 的 flush callback 才把完整标准 RGB565 帧交给 LCD BSP；
4. LCD BSP 确认 `DMA2D->CR.START==0` 后同步执行 full-frame RGB565 -> ST7789 wire-order bridge；
5. DMA2D 完整复制进 LCD 内部 framebuffer 且 LCD 接受后，LVGL 源 draw buffer立即 `flush_ready`；SPI5 DMA 之后只读 LCD framebuffer。

`lvgl_port` 不配置 native draw 的 address/format/mode，也不启动其 transfer。为避免最终 full-frame bridge 清掉同一 DMA2D 的 sticky flags，port 会在 **handler 开始前清旧 flags，并在 LVGL flush callback 刚进入、bridge 尚未启动之前截取 TC/error**；没有 flush 的 handler 才在返回处补采。真正启动 transfer 的只有 LVGL Pack draw unit 和 LCD BSP。

#### 8.5.4 full-frame bridge Cache 顺序

bridge 继续使用 Stage-1 已实板验证的整屏协议：

1. 源 LVGL draw buffer先做 TX prepare；当前 WT 区 CPU store 已同步到 SDRAM，因此 helper 只执行 DSB，**不再每帧无意义 Clean 153.6 KiB**；若未来该源改回 WB，统一 helper 会自动恢复必要 Clean；
2. 目标 LCD WB framebuffer在 DMA2D 写前 clean+invalidate，交出写所有权；
3. DMA2D 完整覆盖后 invalidate 目标；
4. SPI5 DMA 直接从 RAM 权威副本读取，**不得重复整帧 clean**；
5. bridge 有超时/错误时，释放 LVGL 源前必须确认 DMA2D 已停止/abort。

启动阶段 RGB565 byte-swap 实机自检继续保留：复用现有两块 LCD framebuffer 对多个非对称特征像素做真实 DMA2D copy/swap，并与软件 wire-order 结果比对。它同时验证 DMA2D clock、CubeMX 初始化、SDRAM/Cache 和输出 byte-swap；失败时 LCD 保持 offline。

Stage-2 **没有新增片内 SRAM 大 buffer**。LVGL 相关大内存仍在外部 SDRAM，只改变低 8 MiB 的 cache policy；LCD 双 framebuffer仍复用原有两块 WB SDRAM。

### 8.6 `lvgl_port` / Demo / Benchmark 分层合同

- `App/LVGL/lvgl_port.*`：只放 LVGL runtime/tick、allocator 扩展、full-screen draw buffers、WT memory-policy 自检、native DMA2D render status 诊断和 `LVGL -> LCD BSP -> SPI5 DMA` flush bridge；**不放具体 Demo 页面和 benchmark 业务状态机**。
- `App/LVGL/lvgl_demo.*`：只创建/销毁/动画化 LVGL 对象；当前提供 9 类动画场景，包含高对象数 Stress Mixer。
- `App/LVGL/lvgl_benchmark.*`：负责压力测试窗口、DWT handler 采样、真实 LCD presented FPS、native DMA2D hit/error/busy、full-frame bridge、flush/backpressure/error、heap 前后/min 以及周期对象树 churn；同时提供 `lvgl bench profile N` 七阶段消融/替代策略诊断，但 profile 不改变正常 benchmark 的测试合同。
- SPI5 DMA 的运行期唯一 owner 仍为 LCD BSP；DMA2D 则按 8.5 节由 LVGL native draw 和 LCD BSP **阶段互斥共享**。App/Demo/Benchmark 都不得直接启动 DMA2D/SPI transfer。
- benchmark 必须走当前真实显示路径，不允许为了得到更漂亮数字绕开 native DMA2D、wire bridge、SPI5 DMA、LCD BSP 或 cache/ownership 合同。

当前 9 个 Demo 场景（默认每 6 s 自动轮播；`lvgl scene N` 手选后锁定，`lvgl scene auto` 恢复轮播）：

| N | 场景 | 主要压力/视觉类型 |
|---:|---|---|
| 0 | Particle Swarm | 32 粒子，X/Y 双轴运动，部分 shadow/glow |
| 1 | Equalizer | 24 柱高度动画，bounce/ease，部分 shadow |
| 2 | Motion Cards | 12 卡片 + 文字，位移、透明度、圆角、border、shadow |
| 3 | Text Stream | 14 条移动文字 + 48 alpha tiles |
| 4 | Bubble Morph | 28 气泡，尺寸/X/Y/透明度动画 |
| 5 | Scanlines | 10 扫描带 + 36 marker |
| 6 | Comet Rain | 26 彗星，X/Y/alpha + glow |
| 7 | Parallax Lanes | 4 层 × 10 blocks，多速率视差 + width 动画 |
| 8 | Stress Mixer | **146 objects / 363 animations**；专用 benchmark 高压场景 |

Stress Mixer 包含 128 个动态 tile、16 个移动文字和 2 个 header label；同时覆盖位置、尺寸、alpha、shadow、border/radius、transform rotation、文字与频繁对象生命周期。它故意包含大量 DMA2D **能加速**和**不能加速**的任务，用来衡量真实混合 renderer，而不是构造纯 fill 的“漂亮跑分”。

Benchmark 合同：

- 命令：`lvgl bench [1..120]`，默认 15 s；`lvgl bench stop` 可提前结束；
- 始终锁定 Scene 8，完整压力树要求至少 **146 objects / 363 animations**；初次构建达不到则拒绝启动；每 **2 s** 销毁/重建整棵压力对象树，持续制造 allocator/object lifecycle churn；
- 每 **250 ms** 采 heap 最小值；before/after 都在同一个 Stress Mixer 对象规模下采样；
- FPS 只使用 `LCD_GetPresentedFrameCount()` 的真实 presented frame；全窗口平均 + 每 **500 ms** min/max；
- port 精确累计 `lv_timer_handler()` DWT cycle，benchmark 用窗口差值得平均/`handlerCPU`，并保留 max latency；`handlerCPU` 只代表 handler 周期占比，不等于整个 super-loop CPU；
- 输出 flush request/submitted/completed/deferred/error、LCD error、heap free before/after/min、largest block、rebuild、churn avg/max、最小 objects/anims 与 `integrityFail`；
- 输出 DMA2D full-frame bridge calls 与 DWT avg/max；
- **Stage-2 新增 native DMA2D 真实性指标：** 每个 handler 前清旧 sticky flags，并在 flush callback 进入且 full-frame bridge 尚未清 flags 时采 TC/error；无 flush 的 handler 返回处补采。`native handler-hit` 表示该 handler 至少真实完成过一笔 native DMA2D transfer，`native err` 表示 CE/CAE/TE，`native busy` 表示阶段互斥合同被破坏；
- `PASS=1` 只授予按计划跑完整窗口且：presented frame >0、native handler-hit >0、native err=0、native busy=0、bridge calls>0、flush/LCD error=0、压力树完整；手工 stop 必须 `completed=0` 且不能 PASS；
- 不设置武断 FPS 及格线。Stage-2 的性能价值以与 Stage-1 实板基线（60 s：**2.8 FPS / handler 312731 us / handlerCPU 88.0%**）的 A/B 差异以及未来业务 deadline 判断。

Profile 诊断合同（用于“找瓶颈”，**不能替代**普通 benchmark）：

- 命令：`lvgl bench profile [7..120]`，默认 30 s；总时长平均分给 7 个阶段，`profile 15` 即每阶段约 2.14 s；UART 会立即打印 START/PHASE，阶段重建与 handler 边界会使实际 wall time 略大于请求时长，DONE 同时打印 requested/wall；
- 阶段固定为 `full / no-shadow / no-round / no-text / no-rotation / sprite-rot / dma2d-flat`；每阶段都保持 **146 objects / 363 animations**，禁用的视觉特性用 no-op+invalidate 等方式保留 animation callback/刷新压力，避免通过减少对象/动画数量作弊；
- profile 故意关闭 2 s allocator churn，各阶段切换时的对象树重建发生在计时基线建立之前，因此阶段差异主要反映 renderer，而不是 allocator 重建时间；
- `LV_EVENT_DRAW_TASK_ADDED` 只在 profile 打开，记录 fill/border/shadow/text/image/layer/other 等 task 组成。事件发生在 draw-unit evaluate 前，因此 `eligibleFill` 只是按 LVGL 9.5 DMA2D fill 条件预测的可接管 fill，不伪装成真实 DMA2D transfer；真实 native DMA2D 仍以 port 的硬件状态采样为证据；
- 输出 `task/handler` 和 `eligibleFill%`，用于避免“阶段 FPS 不同导致累计 task 数不可直接比较”的误读；
- `no-shadow/no-round/no-text/no-rotation` 相对 `full` 的 handler 下降幅度用于定位最昂贵视觉特性；`sprite-rot` 只把原来 32 个高频通用 transform rotation tile 改成 SDRAM 预计算 ARGB8888 小帧 + DMA2D-eligible image blend，仍保持 146 objects / 363 animations，用来验证“预计算换 CPU”是否值得用于真实 UI；`dma2d-flat` 去掉 shadow/radius/text/rotation/border，并把 tile opacity 动画改为 `bg_opa`，作为 DMA2D-friendly fill 路径的近似下限；
- profile 会增加 draw-task event 计数开销，**最终真实 FPS/handler 仍必须回到 `lvgl bench N` 复测**。

## 9. ST7789 240×240 / 240×320 双尺寸合同

### 9.1 只改一个面板选择项

文件：`BSP/Display/lcd.h`

```c
#define LCD_PANEL_TYPE LCD_PANEL_ST7789_240X320
```

换 240×240：

```c
#define LCD_PANEL_TYPE LCD_PANEL_ST7789_240X240
```

之后必须 **Rebuild All**。

不要在业务代码里再写第二套 240/320、115200/153600 之类帧尺寸魔数。

### 9.2 自动推导内容

由 `LCD_PANEL_TYPE` 自动推导：

- `LCD_WIDTH/LCD_HEIGHT/LCD_PIXELS`；
- LCD framebuffer 大小；
- SPI 整帧字节数；
- CASET/RASET 窗口；
- LVGL 分辨率和双缓冲大小；
- Camera capture/crop/ROT90 映射；
- DSP/Cube/UI 绘图边界。

### 9.3 240×240 的 GRAM offset

ST7789 内部物理 GRAM 按 240×320 处理。当前常见 240×240 rotation table：

- MADCTL `0x00`：`(0,0)`
- MADCTL `0x60`：`(0,0)`
- MADCTL `0xC0`：`(0,80)`
- MADCTL `0xA0`：`(80,0)`

代码包含编译期 GRAM 越界保护。不同厂家模组的玻璃裁切可能不同；如果画面整体偏移，只调整 `LCD_240X240_OFFSET_*` 宏，不要修改 framebuffer/LVGL/Camera 尺寸代码。

### 9.4 不做运行时物理尺寸“自动识别”

ST7789 控制器不能可靠告诉 MCU 外接玻璃到底是 240×240 还是 240×320。当前设计是：**一个编译期开关，其余全部自动适配**。

---

## 10. Camera / OV2640 合同

### 10.1 屏幕尺寸到采集路径

当前 App 根据 LCD 逻辑尺寸自动规划 Camera：

- 240×240 LCD：Camera capture 240×240，DIRECT 映射；DMA ring 为两个 240×240 frame；单 circular DMA，HT/FRAME 发布两槽。
- 240×320 LCD：Camera capture 320×240，ROT90 CW 映射成 240×320；HAL DCMI 进入 double-buffer path。

不要在 Camera 层再创建独立的“固定 240×320”显示假设。

### 10.2 Camera DMA buffer

Camera frame ring 放 Non-cache SDRAM，因此 DCMI DMA 写入不依赖 CPU DCache invalidate。

Camera 描述符、序号、ownership 状态保持片内 SRAM；不要为了省几十字节把 ISR 高频状态也强行外放。

### 10.3 运行期调参错误处理

`mirror/flip/saturation/brightness/contrast/effect/colorbar` 的运行期设置会：

1. 必要时停止采集；
2. SCCB 写传感器寄存器；
3. 按之前的 streaming request 恢复采集。

**恢复采集失败必须向命令层返回错误，禁止把“寄存器设置成功但流没恢复”打印成 OK。**

BSP 的 `StartStreaming()`/`Service()` 保留 request + backoff/retry 机制，后续仍可自动恢复。`StartStreaming()` 的返回值必须反映**实际 DMA 状态**：如果此前启动失败、当前只是保留 streaming request 等待 `Service()` 重试，则必须返回错误，不能因为 request 已置位就返回 OK。

---

## 11. LCD / DMA2D / SPI DMA 所有权合同

- **SPI5 TX DMA 的唯一运行期 owner 是 LCD BSP。** App/LVGL/Camera 不得直接调用 `HAL_SPI_Transmit_DMA()` 抢 SPI5。
- **DMA2D 是显示链阶段互斥共享资源，不再是 LCD BSP 独占：**
  - LVGL 9.5 Pack native draw unit在 `lv_timer_handler()` render 阶段配置/启动符合条件的 DMA2D draw；
  - LCD BSP只在 render 全部完成后的 flush 阶段配置/启动 full-frame wire bridge；
  - 二者都必须在开始前看到 `DMA2D->CR.START==0`，裸机主线程内禁止重叠；
  - `lvgl_port` 只观察/清理 status flags 做真实性/错误诊断，不启动 transfer；
  - App/Demo/Benchmark 不直接配置/启动 DMA2D。
- `LV_USE_DRAW_DMA2D_INTERRUPT` 固定为 **0**；当前项目没有 RTOS/异步 DMA2D draw owner。不要擅自开启 DMA2D transfer IRQ 并引入第二套生命周期。
- LVGL 标准 RGB565 通过 `LCD_TryPresentRGB565FrameDma2D()` 进入最终显示链；Camera/其它已经是 ST7789 wire-order 的外部帧仍走 `LCD_TryPresentWireRGB565Frame()`，不要重复 byte-swap。
- LCD BSP 内部双 framebuffer 位于 **20 MiB WB SDRAM**；bridge 直接复用这两块目标，不新增第三整屏 buffer。
- 一帧被 LCD 接受后，CPU 在 `InUse` 清除前不得继续写该 framebuffer。
- DMA2D 写 WB framebuffer 时遵守 8.5 节 clean/invalidate 所有权交接；DMA2D 完成后 SPI5 DMA 直接读 RAM 权威副本，不重复整帧 clean。
- bridge 继续 polling 完成；发生错误/超时必须在释放 LVGL 源 buffer 前确认 transfer 已停止/abort，必要时复位 DMA2D IP。
- LCD command/window 小 DMA buffer位于 Non-cache SDRAM。
- SPI ISR 默认只发布事件、状态机由 `LCD_Service()` 推进；Stage-15 `SPI-FAST` 是显式 benchmark/极限模式例外，仅在 HAL EOT 已收尾且 handle READY 后有界续接下一 DMA phase，禁止 cache/渲染/分配/re-init。
- SPI5 固定 **80 Mbit/s** 板级长期实测稳定超频；禁止回退旧 60 Mbit/s 注释/工程。

## 12. UART DMA 合同

- USART1 当前 2,000,000 baud / 8N1。
- TX/RX DMA/ring/staging 大缓冲位于 Non-cache SDRAM。
- printf/命令行 CPU-only scratch 可放 Cached SDRAM。
- BSP_UART 是 UART DMA 的唯一 owner；App 不直接启动 UART DMA。
- UART ISR/回调只更新轻量事件/计数，恢复和输出在主循环处理。

---

## 13. DMA / Cache / 总线可达性合同

不要把“有地址”误认为“某个 DMA master 一定可访问”，也不要把“Cacheable”简单等价成 Write-Back。当前项目同时存在 WT/WB/NC 三种 SDRAM policy。

- DMA1/2：不要把 DMA buffer 放 ITCM/DTCM。
- DMA2D：工程白名单允许访问 Flash、AXI SRAM、D2 SRAM1/2/3、FMC SDRAM；Stage-2 实际使用两类 SDRAM：
  - LVGL native draw目标：低 8 MiB WT；
  - full-frame bridge目标：中间 20 MiB WB LCD framebuffer。
- MDMA：项目内存白名单允许访问已确认区域；未启用前不要为了“可能以后用”新增 owner。
- BDMA：本工程优先 MPU Non-cache SRAM4；不要假设 BDMA 可直接访问 FMC SDRAM。
- DMA RX 最优先使用 Non-cache 独占缓冲。
- 普通 WB RAM -> DMA TX：提交前 clean。
- 普通 WB RAM <- DMA write：只有 buffer 独占完整 cache line并执行正确 clean/invalidate ownership 才允许；否则用 NC 或专门设计 policy。
- **WT LVGL 区：** CPU write 会到 SDRAM，因此避免 native DMA2D 局部 invalidate 丢 CPU dirty line；但 DMA2D 写后 CPU cache 仍可能有 stale line，所以 LVGL native draw unit 的 invalidate 不能删。
- cache range 运算必须防溢出并按 Cortex-M7 32-byte cache line考虑边界。
- `BSP_Memory_DMA2DCanAccess()` 只表示总线可达，不证明 cache ownership 正确；是否 WT/WB/NC 必须由专门 region helper / MPU 合同判断。

优先使用 `BSP/Memory/bsp_memory.h/.c` 已有 API，不要各模块自己发明一套 Cache maintenance。

## 14. Fault 诊断合同

Fault 诊断故意不修改 CubeMX startup/`stm32h7xx_it.c`：

- 使用 Arm linker `$Sub$$HardFault_Handler` / MemManage / BusFault / UsageFault 接管；
- startup 保持 CubeMX/Keil 可生成；
- 使用 linker 自动符号 `STACK$$Base/Limit` 监测真实 MSP stack；
- Fault wrappers 已带 `used + naked`；C 终点带 `used + noinline + noreturn`，用于抵抗当前全局 LTO；
- Fault 记录留片内 SRAM，不能依赖外部 SDRAM 正常；
- Cortex-M7 扩展 FPU 异常帧情况下，当前 SP 仍按现有实现读取 core frame 的 R0..xPSR，**不要擅自再加 18 words 偏移**。

如果未来切换到非 Arm linker/GCC 工具链，`$Sub$$` 合同必须重新设计；不要假设可直接移植。

---

## 15. CubeMX 生成文件边界

当前 R9 精简包保存以下 CubeMX 层文件：

- `Core/Src/main.c`（存在历史人工 USER CODE）；
- `Core/Src/fmc.c`（存在受保护 USER CODE / ST 原文）；
- `Core/Src/quadspi.c`、`Core/Inc/quadspi.h`（由权威 `.ioc` 可再生，本包同时保存以固定本轮 QSPI 生成结果）。

人工长期逻辑必须位于 CubeMX `USER CODE` 区；`quadspi.c/.h` 不承载 W25Q64 业务逻辑，重新 Generate 后应允许由 CubeMX 正常覆盖。

### 15.1 接手人注意事项——修改生成层时

- 优先通过 `.ioc` 表达硬件配置。当前权威 `.ioc` 已包含 DMA2D，并保留 SPI5 80 Mbit/s/PLL3 对应配置；后续 Generate 不得把 DMA2D 关掉或把 SPI5 回退到 60 Mbit/s。
- **CubeMX `User Constants` 也是 `.ioc` 的一部分。**凡 DMA2D/MPU/时钟/外设初始化中可以用 CubeMX `User Constants` 表达的常量，必须直接写入权威 `.ioc`，不得为了方便在 App/BSP `.c/.h` 再复制一套同义宏/数值形成双重配置源。
- 如果接手人不确定当前 CubeMX 版本的 `User Constants` 在 `.ioc` 中具体如何序列化，**不要猜字段名，也不要退回手写 `.c/.h` 常量**；应让项目所有者在 CubeMX 中手工添加一个示例并提供新的 `.ioc`，通过前后 diff 学习正确格式后再修改。
- 运行期动态参数、地址、宽高、timeout 和统计值可以留在人工源码；但“CubeMX 本来就能生成/维护的固定硬件参数”不应在源码中建立第二份配置合同。
- 业务逻辑放 `App/` 或 `BSP/`。
- 人工业务修改 `main.c/fmc.c` 时只放 `USER CODE` 区；但由权威 `.ioc` 触发的 CubeMX 正常生成/重排（例如新增 `MX_QUADSPI_Init()` include/call）不受这一限制。
- 不要修改 startup、`system_stm32h7xx.c`、`stm32h7xx_it.c` 的非 USER CODE 区来实现长期功能。

### 15.2 可读性、注释与 `.c/.h` 数量合同

当前人工维护模块边界已经按 owner/职责分开；**不要为了形式上的“更模块化”继续新增人工 `.c/.h`**。R9 字体资源收口后 App+BSP 共有 36 个 `.c/.h`；其中 `quadspi.c/.h` 是 CubeMX 外设 ownership 的可再生生成文件，`app_fonts.c/.h` 是本轮唯一新增的业务 owner，因为把 pointer-free AFN1 payload 还原成 LVGL `lv_font_t` 既不属于通用 AppAssets，也不应塞进 Demo/BoardAssets。除此之外不要强行拆分/合并 Camera 寄存器表、UART/LCD/Camera/LVGL/Storage 模块；以后只有在职责仍单一、导航更简单且不会形成巨型多-owner 文件时才允许调整模块数量。

手册级注释遵循以下规则：

- 优先解释 **为什么、所有权、调用上下文、时序、单位、边界、失败/恢复语义、芯片限制**；
- 不写“`uint32_t x` 是一个 uint32_t 变量”这类逐字复述 C 语法的机械注释；
- 公开 BSP/App API 应写清输入单位、是否允许 NULL/越界、返回值代表“排队/提交/真正完成”中的哪一层；
- IRQ/主循环共享状态必须说明谁写、谁读以及 DMB/临界区的意义；
- 热路径优化必须同时说明对应的 C 语言安全性（对齐、aliasing、overflow）和为什么不能简单替换成看似更短的写法；
- CubeMX 生成文件仍只允许在 USER CODE 区增加长期人工注释/逻辑，不能为了统一风格重排生成区。

---

## 16. 主循环与 ISR 规则

- 当前架构是裸机 cooperative super-loop，不是 RTOS。
- ISR 只做最小事件发布/计数/邮箱更新。
- 不在 ISR 内做 `HAL_Delay()`、阻塞 SPI/UART、复杂错误恢复、LVGL 对象操作。
- `App_Run()` 高频调用各 Service。
- LVGL `lv_timer_handler()`、LCD service、Camera service、UART service 都必须持续获得主循环时间片。
- 新增长期阻塞操作前必须评估是否会拖死 LCD DMA 完成消费、Camera watchdog、UART ring 和 LVGL timer。

---

## 17. 常用串口自检命令

当前 help 中主要命令：

```text
status
help
lcd test [1..1000]
lcd test stop
lcd fps [1..120]
lcd fps stop
page N
cube
lvgl
lvgl scene 0..8|auto
lvgl bench [1..120]
lvgl bench opt release [1..120]     # Stage-20 RC gate，`rc` 为别名
lvgl bench profile [7..120]
lvgl bench stop
camera
cam test [1..1000]
cam mirror on|off
cam flip on|off
cam sat -2..2
cam bright -2..2
cam contrast -2..2
cam effect normal|negative|bw|bwneg
cam colorbar on|off
next
prev
auto on|off
```

`cam test N` 中的 `N` 是 **DCMI 完整采集帧目标**，不是“必须显示 N 帧”。Camera 可能比 SPI LCD 快，因此自检通过条件是：达到 N 个完整 capture、Camera/LCD 无新增错误，并且测试期间至少有一笔 Camera 帧提交真正进入 LCD presented 完成状态。日志同时区分 captured / displaySubmit / presented 语义，禁止再用采集帧数冒充整条 Camera->LCD 显示帧数。

每次对 DMA/Cache/SDRAM/LVGL/Camera 做结构性修改后，至少跑：

1. `status`
2. `lcd test`
3. `lcd fps`
4. `lvgl`
5. `lvgl bench 15`（结构性 LVGL/内存/DMA2D 修改后至少跑一次；需要更长可到 120 s；确认 `native handler-hit > 0`、`native err/busy=0/0`、DMA2D bridge calls > 0，并记录 handler/FPS/bridge A/B）
6. `lvgl bench profile 15`（仅在定位 LVGL renderer 瓶颈时运行；完成后必须再用普通 bench 验证真实收益）
7. `camera`
8. `cam test`
9. Camera runtime settings

---

## 18. 修改屏幕尺寸后的强制验证

切换 240×240/240×320 后：

1. 只修改 `LCD_PANEL_TYPE`；
2. **Rebuild All**；
3. 看启动日志确认 `LCD: ST7789 ... logical=...`；
4. 跑 `lcd test`；
5. 跑 `lvgl`；
6. 跑 `camera` + `cam test`；
7. 若 240×240 仅出现整体位移，优先校准 `LCD_240X240_OFFSET_*`，不要修改所有 buffer 尺寸。

当前源码已有编译期 GRAM bounds 检查，错误 offset 应在编译阶段暴露。

---

## 19. 每次重要修改后的链接/内存检查

成功 Rebuild 后检查 `.map`：

- 普通 `.data/.bss` 是否主要在 AXI SRAM；
- STACK/HEAP 是否在 DTCM；
- `RW_SDRAM_WT` / `.bss.sdram_wt` 是否严格位于 `0xC0000000..0xC07FFFFF` 8 MiB WT 区；
- LVGL builtin `.bss.lv_mem_init.work_mem_int*` 是否也进入 `RW_SDRAM_WT`，不能回普通 AXI SRAM/WB SDRAM；
- `RW_SDRAM` / `.bss.sdram` 是否位于 `0xC0800000..0xC1BFFFFF` 20 MiB WB 区；
- `RW_SDRAM_NC` / `.bss.sdram_nc` 是否位于顶部 4 MiB NC 区；
- LCD 双 framebuffer应在 WB SDRAM；LVGL 双 draw buffer + extra heap应在 WT SDRAM；
- RTE 中 native DMA2D draw 源文件来自 LVGL 9.5 Pack，不应被复制成项目第二份手工源码；
- 不应出现 L6406E / region overflow；
- 不应出现因为 Stage-2 新组件导致 AXI/DTCM/D2/SRAM4 突然增加几十/几百 KiB 的大对象。

如果要进一步释放内部 SRAM，仍优先迁**容量型数组**，不要迁 HAL/ISR/lv_global/Fault 等控制结构。

## 20. 当前最终审查已经明确修正的项目

本交接版相对早期版本已确认并处理：

- 普通 RW/ZI 不再全部挤入 128 KiB DTCM，默认由 512 KiB AXI SRAM承担；片内 SRAM继续为未来其它功能/实时热点保留；
- LVGL Stage-2 大内存改为低 **8 MiB WT SDRAM**：builtin heap、双 draw buffer、额外 4 MiB heap/dynamic layer allocator；LCD/DSP 等普通容量型对象位于中间 **20 MiB WB SDRAM**；Camera/UART DMA 位于顶部 **4 MiB NC SDRAM**；
- `.ioc` MPU 新增 Region3 8 MiB WT override，scatter 新增 `RW_SDRAM_WT`；port runtime既验证自己的 buffers/第一次 allocator probe地址，又直接核对 MPU Region3 的 base/size/TEX/C/B/S/XN/AP/SRD 属性，任一漂移进入 stage=9；
- Keil RTE 选择 LVGL 9.5 `Acceleration / GPU STM32-DMA2D` component；port 编译期强制 `LV_USE_DRAW_DMA2D=1`、`LV_USE_DRAW_DMA2D_INTERRUPT=0`；
- DMA2D 从 Stage-1 “仅 LCD bridge”升级为 Stage-2 “LVGL native render + LCD wire bridge”阶段互斥共享；port 增加 native handler-hit/error/busy 真实性诊断，benchmark PASS 要求真实 native DMA2D hit >0；
- Stage-1 由项目所有者完成 60 s 实板 Stress Mixer：2.8 FPS、handler 312731 us、handlerCPU 88.0%、bridge 2059 us、error/integrityFail=0；该结果作为 Stage-2 固定 A/B 基线；
- 4 MiB LVGL pool 根据当前 TLSF limit 自动切片，实板 Stage-1 验证 34/34；`lv_global` 保持片内 SRAM；
- LVGL 初始化失败不再静默假切页，LCD未就绪 stage=7、extra heap不完整 stage=8、WT policy错误 stage=9；`lv_init()` 后失败保持 sticky；
- `lvgl_port` 收窄为显示链/runtime 移植；Demo/benchmark独立；9 类动画 + Stress Mixer 146 objects / 363 animations；benchmark每2秒重建并统计真实 presented FPS、DWT handler/churn、heap、native/bridge DMA2D与错误；手工 stop不能 PASS；
- Camera/UART/SPI 的 DMA 大缓冲按 NC SDRAM 规划；Camera ring有 alignment/容量断言；
- DSP 工作数组当前外放 WB SDRAM，但明确为非强实时阶段性放置，未来按 deadline/cycle 实测可迁 DTCM/AXI/ITCM/分块流水；
- 240×240 / 240×320 仍由单一编译期开关自动推导，带 ST7789 GRAM offset 越界编译期检查；
- Camera runtime setting后的 streaming 恢复、StartStreaming 返回语义、自检 captured/displaySubmit/presented 语义已修正；
- LCD RGB565 快路径已去掉 strict-aliasing UB；公开 blit拒绝危险 overlap；UART/LCD/Camera tick/sequence使用无符号半空间回绕语义；
- Fault 诊断使用 Arm linker `$Sub$$...` 原生接管，不 patch CubeMX startup；`.ioc` 不依赖外部脚本 hook。

## 21. 当前审查状态与不能夸大的部分

### 已确认

- Stage-1 已由项目所有者实板确认 LCD、`lvgl`、`lvgl bench 15/60` 正常，60 s：2.8 FPS、handler 312731 us、handlerCPU 88.0%、bridge 2059 us、error/integrityFail=0。
- Stage-2 也已由项目所有者完成实板 LCD/LVGL 与 benchmark 验证：15 s 为 2.8 FPS、handler 303548 us、bridge 1717 us；30 s 为 2.8 FPS、handler 308381 us、native hit=86、err/busy=0/0、bridge 1717 us、integrityFail=0。说明 WT + native DMA2D + bridge + SPI5 80M 当前功能稳定，但复杂 Stress Mixer 的主要瓶颈仍是软件 renderer。
- 当前 Stage-2 代码继续保持 27 个项目内 `.c/.h`，没有为 DMA2D native draw复制/新增一套 LVGL 源文件；native source由固定 LVGL 9.5 CMSIS Pack RTE component提供。
- SPI5 80 Mbit/s、480/240/280 MHz 等板级长期合同没有因为 Stage-2 改回标称值。
- 低 8 MiB WT / 中 20 MiB WB / 高 4 MiB NC 的地址边界已同时写入 `bsp_memory.h`、scatter 和 `.ioc` Region3；仍需由 CubeMX Generate + `.map` 最终证明生成的 MPU_Config/链接结果一致。
- SPI5 DMA 的项目代码运行期调用仍应只在 LCD BSP；DMA2D transfer启动的允许来源只有 LVGL 9.5 RTE native draw与 LCD BSP bridge，port仅做 status诊断。
- Stage-2 没有新增显式 DTCM/AXI/SRAM1..4 大对象。

### 仍必须由实板/本机 Keil 最终确认

当前交接环境没有项目所有者的 Windows Keil/CubeMX 完整 Pack 生成环境和 STM32H743 板卡，因此**任何接手人都不得宣称 Stage-2 已完成 ArmClang 全工程/真机性能验证**。

拿到本版本后应执行：

1. 用包内 `.ioc` CubeMX Generate，确认 `MPU_Config()` 真实生成 Region3 8 MiB WT，并在 `App_Init()` 前完成 MPU/cache/FMC/DMA2D初始化；
2. 恢复包内权威 `.uvprojx/.uvoptx`，Keil RTE确认 `LVGL9 / Acceleration / GPU STM32-DMA2D` 已解析；
3. Keil V6.24 Rebuild All；
4. 检查 `.map` 的 WT/WB/NC 与片内 SRAM占用；
5. 烧录后先看 `status`，确认 LVGL init stage=1、native err/busy=0；
6. 跑 `lvgl`，肉眼检查颜色、圆角、shadow、文字、旋转动画是否无缺块/花屏；
7. 跑 `lvgl bench 15` 和 `60`，必须看到 `native handler-hit > 0`、`native err/busy=0/0`、bridge/error/integrity正常；
8. 需要定位 renderer 时跑 `lvgl bench profile 15` 或 30，观察 7 个阶段 handler delta、task/handler、eligibleFill%；
9. 根据 profile 证据修改后，再回到普通 `lvgl bench 15/60` 与 Stage-1/Stage-2 已记录实测基线做 A/B；
10. 再跑 `camera` + `cam test`、`lcd test`、UART smoke test，确认共享 SDRAM/显示链没有回归。

如果出现新错误，必须基于真实 build log、UART log、map 或真机复现继续定位，不能为了追数字绕过 Cache/ownership。

### 21.1 当前 renderer 优化进度与接手人注意事项——动作顺序

当前已知实板事实：Stage-2 native DMA2D 功能稳定；Stage-4 完成后项目所有者最新一组**同固件、无 DRAW_TASK_ADDED profiler 探针**的真实 A/B 为：

```text
lvgl bench opt 30
frames=305 fps avg/min/max=10.1/8.0/11.2 PASS=1
handler calls=306 avg=77626us max=150048us handlerCPU=79.1%
DMA2D native handler-hit/err/busy=306/0/0
bridge calls=305 avg/max=1717/1718us
heap free 4246144 -> 4246172 min=4246096 big 127424 -> 127424
rebuilds=14 churn avg/max=72466/72668us integrityFail=0

lvgl bench 30
frames=87 fps avg/min/max=2.8/1.4/3.3 PASS=1
handler calls=88 avg=303059us max=385147us handlerCPU=88.1%
DMA2D native handler-hit/err/busy=88/0/0
bridge calls=87 avg/max=1718/1720us
heap free 4242984 -> 4243072 min=4242984 big 127424 -> 127424
rebuilds=14 churn avg/max=147498/148134us integrityFail=0
```

这说明 Stage-4 在保留真实 2 s churn、FULL DBUF、真实 ST7789 present 的条件下，把 handler 从
**303059 us 降到 77626 us（-74.4%）**，FPS 从 **2.8 提到 10.1（3.61×）**。full-frame bridge 仍只有约
1.7 ms，因此继续优化 bridge 的边际价值很低；Stage-5 应研究 sprite 之后剩余的 native DMA2D task/cache
开销与软件 renderer，而不是回头重新猜 rotation。

项目所有者随后在真机运行 `lvgl bench profile 35`，每阶段 5 s，得到以下**最新且已验证** renderer 结果：

| Profile phase | FPS | handler avg | 相对 full | 关键 task 事实 |
|---|---:|---:|---:|---|
| full | 2.7 | 321480 us | 基线 | 248.0 task/handler；eligibleFill 11.6% |
| no-shadow | 3.0 | 310275 us | -3.5% | shadow=0，收益仍很小 |
| no-round | 2.9 | 318728 us | -0.9% | eligibleFill 升到 75.1%，仍被 rotation 主导 |
| no-text | 3.0 | 311082 us | -3.2% | text=0，收益仍很小 |
| no-rotation | 7.8 | 110222 us | **-65.7%** | 删除实时 transform 后出现数量级改善 |
| **sprite-rot** | **8.4** | **100536 us** | **-68.7%** | 1376 image tasks；保留旋转视觉且比 no-rotation handler 再低约 **8.8%** |
| dma2d-flat | 9.4 | 89233 us | -72.2% | 100% fill eligible；只比 sprite-rot 再低约 11.2 ms |

因此当前结论已经锁死：

1. **高频通用 `transform_rotation` 是第一 CPU 瓶颈**；不得再把 shadow/round/text 当作第一优先级猜测；
2. **SDRAM 预计算 ARGB8888 sprite + DMA2D image blend 已由真机证明确实有效**，不是理论方案；
3. `sprite-rot` 相对 full 把 handler 从 321.5 ms 降到 100.5 ms，FPS 从 2.7 提到 8.4；这条策略可以进入正常 Demo/真实 UI；
4. **旧 profile 的 `dma2d-flat=89.2 ms` 不能再视为 Stage-4 的真实下限。**它带有 DRAW_TASK_ADDED 探针，而新的无探针
   Stage-4 `bench opt` 已经达到 **77.6 ms**，反而低于旧 flat。后续必须用新的无探针 A/B 建立 Stage-5 成本模型，
   不得继续用“sprite 到 flat 还剩约 11 ms”作为优化预算。

### 21.2 Stage-4：把已验证 sprite rotation 升级为正式路径

Stage-4 保留**普通 `lvgl bench N` 的实时 transform 基线完全不变**，但把普通 LVGL Demo 的 Stress Mixer（非 benchmark）默认改为预计算 sprite rotation，并增加：

```text
lvgl bench opt [1..120]
```

该命令与普通 benchmark 一样保留：

- 146 objects / 363 animations；
- 2 s 完整对象树 churn；
- FULL DBUF；
- LVGL native DMA2D；
- full-frame wire bridge；
- SPI5 80 Mbit/s；
- 真实 ST7789 presented FPS；
- heap/integrity/error 检查；

唯一差异是 32 个高频 rotation tile 使用正式 sprite 路径。因此：

- `lvgl bench 30` = **LIVE-TRANSFORM-BASELINE**，永远用于历史回归；
- `lvgl bench opt 30` = **SPRITE-ROT-WB-SDRAM**，用于无 profiler event 开销的真实优化收益；
- `lvgl bench profile 35` = 诊断工具，不代替上述两条真实 benchmark。

Stage-4 同时把 sprite cache 从 LVGL WT heap 动态申请迁到**静态 WB SDRAM**：

- 颜色仍只需要 palette 0/4 两套；
- 尺寸由旧 4 桶提高到 **8 桶（5..12 px 每 1 px）**；
- 角度由旧 7 档提高到 **25 档（-12°..+12° 每 1°）**；
- frame 固定 18×18 ARGB8888；
- 像素 cache = `2 × 8 × 25 × 18 × 18 × 4 = 518,400 B`；
- descriptor 也显式放 WB SDRAM；
- cache 首次使用时在 FMC 已就绪后生成，随后对像素执行一次 CPU->DMA ownership clean 并登记为 immutable；
  **注意 Stage-4 stock LVGL 9.5 自己仍会在每次 DMA2D image 前再次 Clean source**，因此“业务代码不再主动 Clean”不等于
  “底层完全没有重复 Clean”。Stage-5 的 cache-aware hook 专门消除这部分已证明冗余的 pre-clean；
- 这批约 0.5 MiB 图形资源**不占 LVGL heap，也不占 AXI SRAM/DTCM/D2/SRAM4**。

这样做符合项目所有者最新内存优先级：**容量换性能优先吃 SDRAM；片内 SRAM 尽量保持空闲。** 当前 20 MiB WB SDRAM 有足够空间承载这类只读图形 atlas，未来类似动画也优先采用同一思路。

### 21.3 Stage-4 已闭环后的动作顺序

Stage-4 的无探针 A/B 已由 30 s 真机数据正式闭环（10.1 FPS / 77.626 ms vs 2.8 FPS / 303.059 ms），因此后续**不得再把“先确认 sprite 是否有效”当作待办，也不得继续使用旧 profile flat 与 sprite 的 11 ms 差值作为预算**。当前动作顺序改为：

1. 每个新固件仍先跑 `lvgl bench 30` 与 `lvgl bench opt 30` 做历史回归，确认 live/sprite 两条固定基线没有被 Stage-5 诊断代码偷偷改变；
2. 再使用 21.4 的 `cache`、`threshold`、`both` 三个无 DRAW_TASK_ADDED 模式拆分 Stage-5 收益；
3. 肉眼检查普通 `lvgl scene 8` 的 25-angle/8-size sprite 动画没有视觉回归；
4. 任何进一步 atlas 扩张都先看 WB SDRAM map/总线压力，而不是 LVGL heap `largest block`；静态 SDRAM section 不受 TLSF 单块 127424 B 限制；
5. 每次优化同时复查 `native err/busy=0/0`、flush/LCD error=0、heap 无持续下降、Stress 146/363 完整，以及 Camera/UART/LCD 共用 SDRAM 时没有回归；
6. 只有 Stage-5 cache/threshold 的真实 A/B 做完以后，才依据新的 residual 数据决定是否继续预渲染 text/round/shadow，而不是先猜下一瓶颈。

为了保持历史可比性，**普通 Stress Mixer benchmark 的 live-transform 负载和普通 `lvgl bench N` 合同不得为了提高 FPS 而悄悄减负；旧 `lvgl bench opt N` 也永久保持 Stage-4 sprite + stock DMA2D evaluator/cache policy。**实际产品/Demo 可以使用经过 A/B 证明更优的策略。

### 21.4 Stage-5 首轮真机结果：threshold 无收益，linker clean hook 被 LTO 绕过

项目所有者已在同一块 STM32H743XIH 真机上完成 Stage-5 的完整 30 s A/B。最新数据：

```text
lvgl bench 30
fps=2.8 handler avg=306041us PASS=1

lvgl bench opt 30
fps=9.9 handler avg=79373us PASS=1

lvgl bench opt cache 30
fps=9.9 handler avg=79239us PASS=0
DMA2D clean calls/scan=0/0B skip WT/IMM=0/0

lvgl bench opt threshold 30
fps=9.9 handler avg=79401us PASS=1
eligible=14147 reject fill/img/pix=4214/0/393251
xfer total/pix R2M/PFC/BLEND=9933/26205870 301/0/9632

lvgl bench opt both 30
fps=10.0 handler avg=79079us PASS=0
eligible=14194 reject fill/img/pix=4228/0/394538
xfer total/pix R2M/PFC/BLEND=9966/26292930 302/0/9664
DMA2D clean calls/scan=0/0B skip WT/IMM=0/0
```

由这批数据正式锁定以下结论：

1. Stage-4 仍稳定：`~79 ms / ~10 FPS`，live-transform 仍约 `306 ms / 2.8 FPS`，所以不能回头重做 rotation；
2. 256 px threshold 在 30 s 真机上**没有可测收益**：79.373 ms -> 79.401 ms，差异处于噪声；
3. threshold 实际拒掉 `4214 / 14147 = 29.8%` 的 DMA2D-eligible task，但全部是 fill，平均只有约 `93 px/task`；
   被拒 pixel 仅约 0.393 M，而继续交给 DMA2D 的任务处理约 26.2 M pixel，因此“小任务很多、像素占比很小”；
4. threshold 后的 `BLEND=9632` 恰好等于 `32 sprite × 301 handler`，说明 Stage-4 的 32 个 ARGB8888 sprite
   **每 handler 都确实走 native DMA2D blend**；这给 cache 优化提供了非常干净的目标；
5. Stage-5 `$Sub$$/$Super$$lv_draw_dma2d_clean_cache` 方案在真实 Pack draw 中**完全没有命中**：cache/both 两组
   `clean/skip` 全为 0，因此 PASS=0 是正确结果。项目启用了 LTO，本文件自己的 probe 能命中并不能证明 Pack 内 fill/img
   的调用仍保留外部符号边界；后续禁止继续依赖这个 linker clean hook；
6. 旧的 256 px threshold 代码保留为实验 A/B，但**不得被描述成已经证明有效的产品优化**。是否最终开启只能看 direct-cache 修复后的新 A/B。

### 21.5 Stage-5B：draw-unit direct cache-aware fast path

Stage-5B 不修改/复制 CMSIS-Pack 中的 `lv_draw_dma2d.c/fill/img`，也不关闭工程全局 LTO。实现改成一个确定可命中的
**LVGL DMA2D draw-unit dispatch callback replacement**：`lv_init()` 后仍找到名为 `DMA2D` 的 unit 并保存原始 evaluator/dispatch，
之后按 benchmark/product flags 动态选择：

- stock：恢复 LVGL 原始 evaluator + dispatch，永久保留 `lvgl bench opt N` 的 Stage-4 timing 基线；
- threshold-only：沿用实板已证明能工作的 evaluator wrapper + counting dispatch；
- cache-aware：stock evaluator + 项目 `lvgl_dma2d_cache_aware_dispatch()`；
- both：threshold evaluator + `lvgl_dma2d_cache_aware_dispatch()`。

**Stage-5B 初版曾暂定产品/Demo 默认只启用 cache-aware。**该决定已被 21.7 的后续真机数据推翻：direct-cache 虽真实命中但无可测收益，Stage-5C 起产品默认恢复 stock DMA2D (`flags=0`)；`cache/threshold/both` 只保留为诊断 A/B。

cache-aware dispatch 的原则是**只在 ownership 能被项目证明时自己配置 DMA2D，其它 task 仍调用 LVGL 9.5 stock helper**：

#### A. immutable variable image fast path

对于 Stage-4 sprite 这类资源，只有同时满足下列条件才直通：

- `LV_IMAGE_SRC_VARIABLE`；
- descriptor/header/data 边界合法；
- flags=0（compressed/custom/premultiplied 等继续回退 stock decoder/helper）；
- source pixel footprint 完整位于 `LVGL_Port_RegisterImmutableDma2dSource()` 登记范围；
- destination footprint 完整位于低 8 MiB WT SDRAM；
- task 已先经过 LVGL stock evaluator，因此 rotation/scale/tile/recolor/blend-format 等原生 eligibility 合同不变。

这里还有一个必须明确的实验语义：LVGL 9.5 的 BIN decoder 对这类 flags=0、未压缩的 variable image 本来也会直接把原像素包装成 decoded draw buffer；Stage-5B 已经由项目自身证明 descriptor/header/data 与 immutable ownership，因此 direct path 会同时省掉这部分 decoder open/close/wrapper 开销。**所以 `opt cache` 应称为“immutable direct-image + cache-aware fast path”，不能把全部收益误写成纯 CleanDCache 收益。**其它 image 仍走 stock decoder/helper。

直通后复现 LVGL 9.5 的 DMA2D PFC/BLEND 配置，但省掉：

- WT destination blend 前的 `CleanDCache`；
- 已一次性 clean 且 immutable 的 WB sprite source `CleanDCache`。

**DMA2D 写完成后的 post-invalidate 保持 stock。**不能因为 destination 是 WT 就删除 invalidate；CPU 后续仍可能读取
DMA2D 写前留在 cache 中的 clean stale line。

#### B. WT alpha fill fast path

对 `opa < LV_OPA_MAX` 且 destination 完整位于 WT SDRAM 的 DMA2D-eligible fill，Stage-5B 直接复现 LVGL 9.5
`lv_draw_dma2d_fill()` 的 blend 配置并省掉 background pre-clean。opaque R2M fill 原本就没有 pre-clean，因此继续调用 stock helper。

这意味着 cache-only 模式不仅优化 32 个 sprite，还可覆盖 WT alpha fill；`both` 模式则仍会先按
256 px 阈值把小 fill 退给 SW，用于判断两个策略组合后是否真的更快。Stage-5B 当前产品默认选择 cache-only，避免把已知中性的 threshold 当作既定收益。

#### C. 可验证诊断合同

Stage-5B 的 `native_dma2d_clean_calls/scan` 含义改为：**若走 LVGL stock helper，本 fast-path task 本来会发生的 pre-clean
site 数/scan bytes**，不是实际执行的 SCB clean 次数；`skip WT/IMM` 是真实被 direct path 省掉的 site。

对当前 32 个 18×18 ARGB8888 sprite，全屏 RGB565 stride=480 B：

```text
每 sprite stock destination scan = 480 * 18 = 8640 B
每 sprite stock source scan      = 72  * 18 = 1296 B
合计                            = 9936 B
32 sprite / handler             = 64 pre-clean sites
最低 avoided scan / handler     = 317952 B
```

所以 30 s / ~300 handler 的 cache/both benchmark，若 Stage-5B 真正命中，理论上至少应观察到约：

```text
~19200 pre-clean sites bypassed
~95 MB stock-equivalent scan avoided
skipWT > 0
skipIMM > 0
native DMA2D transfers > 0
```

实际因为 clipping/alpha fill 可能略有变化。`cache/both` 的 PASS 继续把这些条件设成硬门禁；若仍为 0，则禁止把 FPS 波动当成优化收益。

#### Stage-5B benchmark 命令保持不变

```text
lvgl bench 30
    LIVE-TRANSFORM-BASELINE + stock DMA2D

lvgl bench opt 30
    Stage-4 sprite + stock DMA2D（历史固定基线）

lvgl bench opt cache 30
    sprite + direct cache-aware dispatch

lvgl bench opt threshold 30
    sprite + 256px threshold（已知首轮无收益，保留实验对照）

lvgl bench opt both 30
    sprite + direct cache-aware + 256px threshold
```

下一轮实板判断规则：

1. `bench opt` 先确认仍在约 9.9~10.1 FPS / 77~80 ms；
2. `cache` 必须 PASS=1，并出现大量 WT/IMM bypass；若 handler 明显下降，说明重复 cache maintenance 是真实 residual；
3. `both` 与 `cache` 直接比较。若 `both` 没有稳定胜出，则产品默认应关闭 threshold，不能因为“两个功能都写了”而保留无收益策略；
4. threshold-only 已有一轮 30 s 证据显示 256 px 基本中性，因此在 cache 修复前不再盲扫 64/128/512；
5. 只有 direct-cache 的真机收益闭环后，再决定是否优化 post-invalidate 范围、文字/圆角/shadow 或继续预渲染其它图形资源。

### 21.6 Stage-5B Build Fix 1：LVGL 9.5 private area API 依赖

首次 ArmClang 6.24 Rebuild All 在 `App/LVGL/lvgl_port.c` 的 direct dispatch 处报告 `lv_area_intersect` 未声明。原因不是 9.5.0 缺少该函数，而是它的声明位于 Pack 私有头 `src/misc/lv_area_private.h`，不在公共 `lv_area.h`；LVGL 9.5.0 自己的 `src/draw/dma2d/lv_draw_dma2d.c` 也显式包含这个 private header 后调用 `lv_area_intersect()`。

Fix 1 只在 `lvgl_port.c` 增加：

```c
#include "src/misc/lv_area_private.h"
```

不改区域求交逻辑、不复制 LVGL 源码、不改 `.ioc`/Keil/scatter/MPU/时钟，也不改变任何 Stage-5B benchmark 语义。因为 Stage-5B 本来已经依赖 `lv_draw_private.h` 与 `lv_draw_dma2d_private.h` 的 9.5 draw-unit ABI，这个 include 属于同一层级的明确 Pack-private 依赖；以后升级 LVGL 版本时必须把这些 private ABI 一起重新核对。


### 21.7 Stage-5B 真机结论：cache bypass 与 256px threshold 均不是当前 residual

Stage-5B Fix1 已在 ArmClang 6.24 真机闭环。新的 direct dispatch 这次**确实命中**，因此可以把“hook 没生效”和“策略没有收益”彻底区分开。

30 s 同机结果：

```text
Stage4 stock:
  10.1 FPS
  handler avg = 77772 us

Stage5B cache-direct:
  10.1 FPS
  handler avg = 77904 us
  DMA2D xfer = 14335
  stock-equivalent pre-clean sites = 23143
  stock-equivalent scan = 113191680 B
  bypass WT = 13383
  bypass immutable = 9760
  PASS=1

Stage5B both(cache + threshold256):
  10.1 FPS
  handler avg = 77980 us
  eligible = 14335
  reject fill = 4270
  reject pixels = 395677
  DMA2D xfer = 10065
  stock-equivalent scan bypass = 96975360 B
  PASS=1
```

因此必须把下列结论写成长期约束：

1. Stage-5B direct-cache 已真实跳过约 **113 MB / 30 s** 的 stock-equivalent cache scan，但 handler 没有下降，反而在噪声范围略高。**不能再把 cache pre-clean 当作 77~80 ms handler 的主要 residual。**
2. 这里的 `113 MB` 是 CMSIS cache API 的地址跨度，不等于 113 MB 真实 SDRAM write-back；WT framebuffer 与已 clean immutable atlas 本身没有 dirty payload，因此按 scan bytes 直觉估算成本会严重高估。
3. 256px threshold 再次无收益。它拒掉约 30% 的 DMA2D eligible task，但这些任务只占很少像素；在当前 H743/WT SDRAM 下退回 M7 SW renderer 没有更快。
4. Stage-5B `cache/threshold/both` 全部保留为诊断/回归入口，但**普通产品 Demo 默认恢复 LVGL 9.5 stock DMA2D policy (`flags=0`)**。已经由实板证明中性的 wrapper 不得继续常驻产品态。
5. `cache` 模式统计还证明当前 optimized Stress 每 handler 约有 47 次 DMA2D transfer，其中 32 次稳定对应 Stage-4 sprite BLEND；DMA2D 已经可靠承担它擅长的 image/fill 工作。下一瓶颈应优先从 SW renderer 和 LVGL core/animation/style 开销中定位。

### 21.8 Stage-5C（历史中间版）：低扰动 SW draw-unit DWT profiler

Stage-5C 的中间诊断方向是不再继续猜 shadow/round/text，也不先引入新的视觉降级。该方向在 Stage-6 扩展为 SW + DMA2D 双侧 residual profiler。它当时新增：

```text
lvgl bench opt swprof 30
```

该模式保持：

- Stage-4 sprite rotation；
- LVGL 9.5 stock DMA2D evaluator/cache policy；
- 146 objects / 363 animations；
- 2 s churn；
- FULL DBUF；
- DMA2D full-frame wire bridge；
- SPI5 80 Mbit/s；
- 真实 ST7789 present；
- **不启用 DRAW_TASK_ADDED event probe**。

Stage-6 还增加编译期门禁 `LV_USE_OS == LV_OS_NONE`。原因是 SW task 分类依赖 LVGL 9.5 bare-metal SW unit“每次 dispatch 同步执行一个 task”的语义；若未来改成 RTOS/多 SW draw thread，必须重新设计 profiler，禁止沿用当前统计口径。

唯一新增诊断是包装 LVGL 9.5 的 SW draw-unit `dispatch_cb`。本项目是 `LV_OS_NONE`，LVGL 9.5 stock SW dispatch 每次同步执行一个 task，因此可以在调用原始 dispatch 前后读取 DWT，按真实 task 类型累计 CPU 周期。Stage-6 同时累计**全部 SW dispatch 调用**（含 idle/no-task）和**成功 task dispatch**：handler 总账扣除前者，task 类型明细使用后者，避免把 SW unit 的空轮询成本误归入 `other LVGL`。分类至少包含：

```text
rounded fill
other SW fill
border
box shadow
text (LETTER/LABEL)
SW image
layer
other
```

为了识别原始 dispatch 将执行的 task，wrapper 会额外只读调用一次 `lv_draw_get_available_task()`；这部分额外开销单独统计为 `peekOverhead`，**不计入各 draw task 周期**，并从 `unattributed` 中扣除。`swprof` 因此是诊断模式，FPS 只用于判断探针扰动，不作为最终优化成绩；最终 FPS 始终回到普通 `lvgl bench opt N` 验证。

`swprof` 同时只给 stock DMA2D dispatch 包一层 transfer counter，不改变 evaluator/eligibility，便于确认 DMA2D 任务仍正常发生。结束后必须恢复原始 SW/DMA2D callback。

预期输出：

```text
[LVGLBENCH] SWPROF tasks=... draw=...us avg/handler=...us share=...% peekOverhead=...us unattributed=...us
[LVGLBENCH] SWPROF roundFill n/us=.../... otherFill=.../... border=.../... shadow=.../... text=.../... image=.../... layer=.../... other=.../...
```

下一轮判断规则：

1. 先跑 `lvgl bench opt 30`，确认 Stage-4 stock 仍约 10 FPS / 77~80 ms；
2. 再跑 `lvgl bench opt swprof 30`；
3. 若 `SWPROF draw share` 占 handler 大头，直接按 `us` 最大的 SW task 类型做下一阶段 DMA2D/预渲染优化；
4. 若 `unattributed` 才是大头，则下一步转向 LVGL animation/style/layout/task-dispatch 或 DMA2D 等待/同步，而不是继续预渲染图形；
5. `peekOverhead` 必须单列，不能把 profiler 自身的额外 task-list lookup 误判为业务 residual。

## 22. 接手人注意事项——一句话规则

> **先完整阅读本文件；保留 CubeMX + Keil 双工具边界和 80M/超频合同，不引入脚本/.extSettings/第二工程，不手算变量 SDRAM 地址；LVGL native DMA2D 可写内存固定用低8MiB WT、普通容量数据用20MiB WB、DMA共享用顶部4MiB NC；片内SRAM/TCM能不用就不用、尽量留给未来功能/实时热点；容量型图形缓存可大胆使用SDRAM；DMA2D只允许LVGL render与LCD flush阶段互斥共享；每次修改以真实 build/map/UART/实板证据闭环。**
## 23. DMA2D Stage-2 恢复与验证清单

本阶段权威硬件工程文件仍是项目根目录 `STM32H743XIH_fixed.ioc` 与 `MDK-ARM/STM32H743XIH_fixed.uvprojx/.uvoptx`。精简包不手工伪造 CubeMX/RTE 可再生文件。

### 23.1 CubeMX Generate

用包内 `.ioc` 生成后至少确认：

1. DMA2D 仍已启用，`MX_DMA2D_Init()` 在 `App_Init()` 前执行；
2. SPI45 kernel = 160 MHz、SPI5 `/2` = **80 Mbit/s**，不得回退；
3. MPU whole SDRAM Region0 保持 32 MiB普通可缓存基线；
4. NC top 4 MiB Region1 与 SRAM4 NC Region2 保持；
5. **Region3 = 0xC0000000 / 8 MiB / TEX0 / Cacheable / Not Bufferable / Not Shareable / XN**，覆盖低 8 MiB 成为 LVGL/DMA2D WT 区；
6. FMC/SDRAM 280/约140 MHz 与 refresh 1074 等板级实测合同不变。

### 23.2 Keil/RTE

恢复权威 `.uvprojx/.uvoptx` 后确认：

1. ArmClang V6.24、原 Packs/defines/scatter保持；
2. LVGL Essential仍为 9.5.0；
3. 新增且只有一份 `LVGL9 / Acceleration / GPU STM32-DMA2D` RTE component；
4. 由该 Pack component提供 `lv_draw_dma2d.c / fill / img`，不要把它们复制到 App/BSP；
5. build中 `LV_USE_DRAW_DMA2D=1`、`LV_USE_DRAW_DMA2D_INTERRUPT=0`；
6. `dma2d.c` 与 STM32H7 HAL DMA2D driver仍由 CubeMX/DFP按正常工程生命周期生成/引用。

### 23.3 Map 门禁

Rebuild All 后检查：

- LVGL两块 full draw buffer + 4 MiB extra heap在 `RW_SDRAM_WT`；
- builtin `work_mem_int`也在 WT；
- LCD双 framebuffer / DSP等在 20 MiB WB；
- Camera/UART DMA buffers在 4 MiB NC；
- AXI/DTCM/D2/SRAM4没有出现 Stage-2 引入的大容量增长；
- 无 region overflow / duplicate LVGL DMA2D sources。

### 23.4 实板功能/性能门禁

依次执行：

```text
status
lcd test
lvgl
lvgl bench 15
lvgl bench profile 15
lvgl bench 60
camera
cam test
```

`lvgl bench` 重点看：

```text
native handler-hit/err/busy = >0 / 0 / 0
bridge calls > 0
flush err = 0
lcdErr = 0
integrityFail = 0
stress-min = 146 / 363
heap 无持续下降
```

然后与 Stage-1 60 s 实板基线比较：

```text
Stage-1 FPS avg      = 2.8
Stage-1 handler avg  = 312731 us
Stage-1 handler max  = 397386 us
Stage-1 handlerCPU   = 88.0 %
Stage-1 bridge avg   = 2059 us
```

Stage-2 的第一目标是降低 `handler avg/max` 和 `handlerCPU`，并在同一 Stress Mixer 下提高/稳定真实 presented FPS；bridge 约 2 ms 本来就不是主要瓶颈。若性能没有改善甚至退化，先检查 native hit是否足够、WT allocator/churn代价和可加速 task比例，不得通过关闭正确的 Cache ownership 来“优化”数字。

Stage-2 的成功标准是：**原生 DMA2D 确实工作、WT/WB/NC ownership 正确、80M SPI5稳定、复杂软件绘制无回归、片内 SRAM仍保持空闲策略，并且 A/B 数据证明硬件卸载有实际价值。**

### 21.9 Stage-6：剩余约 78 ms handler 的可加法 CPU 分解（历史已验证）

Stage-5B 真机结果已经完成两条假设的否定性验证：

- Stage4 stock：`10.1 FPS / 77772 us handler`；
- direct-cache：真实跳过 `23143` 个 stock pre-clean site、约 `113191680 B` scan span，但 `77904 us`，无可测收益；
- threshold-256：首轮已经拒绝约 30% eligible 小 task，仍无收益；
- both：`77980 us`，仍无收益。

因此 **Stage-6 禁止继续把 pre-clean 或 256px threshold 当成主要瓶颈**。普通产品/Demo 默认回到 LVGL 9.5 stock DMA2D (`flags=0`)；`cache/threshold/both` 只保留为历史诊断 A/B。

Stage-6 新增命令：

```text
lvgl bench opt residual 30
```

兼容别名 `lvgl bench opt swprof 30`，但文档和接手人应优先使用 `residual`。

该模式保持：

- Stage4 `SPRITE-ROT-WB-SDRAM` 视觉树；
- 146 objects / 363 animations；
- 2 秒整树 churn；
- FULL DBUF；
- LVGL 9.5 stock DMA2D **eligibility 与 stock fill/image helper/cache 语义**；
- DMA2D full-frame wire bridge；
- SPI5 80 Mbit/s 与真实 ST7789 present；
- 不挂 `LV_EVENT_DRAW_TASK_ADDED`，避免旧 profile 的事件探针干扰。

#### 21.9.1 SW renderer 计时

当前工程 `LV_OS_NONE`，LVGL 9.5 SW draw unit 的 `dispatch()` 会同步执行一个完整 task。Stage-6 只在 residual benchmark 中包装 SW dispatch：先只读 peek 当前 task 类型，再调用原始 dispatch，用 DWT 精确累计实际 CPU 周期，分类为：

- rounded fill；
- other fill；
- border；
- box shadow；
- text (`LETTER/LABEL`)；
- image；
- layer；
- other。

peek 本身的周期独立记为 `SWpeek`，不得误算成产品 renderer 成本。

#### 21.9.2 native DMA2D 计时

DMA2D 在 `LV_OS_NONE` 下不是“一个 dispatch 调用内同步完成”的模型：一次 dispatch 启动 DMA2D，后续调度再次进入 DMA2D unit 时检查 `START`，完成后才做 post-invalidate。因此 Stage-6 不能把简单的函数调用时间冒充硬件执行时间。

Residual 模式临时使用一份与 LVGL 9.5 stock polling dispatch 控制流等价的诊断 dispatch，但 fill/image **仍调用 Pack 原始 helper**，不启用 Stage5B cache bypass，也不改变 evaluator。它累计：

- `DMA2Dcpu dispatch`：所有 DMA2D dispatch 调用消耗的 CPU 周期；这是可与 SW/bridge 相加的 CPU 时间；
- `setup`：Pack stock fill/image helper 的 CPU 周期，包含其 pre-clean、image decoder/wrapper、寄存器配置和 START；
- `post-invalidate`：DMA2D 完成后 `lv_draw_dma2d_invalidate_cache()` 的真实 CPU 周期；
- `busy polls`：调度器进入 DMA2D unit 时发现 `START` 仍为 1 的次数；
- `active-span`：helper 返回后到调度器第一次观察到 DMA2D 完成的 DWT wall-span。

**active-span 不是可相加 CPU 时间。** 在 LVGL draw dispatcher 中，它可能与 SW renderer 工作重叠，只用于判断调度观察到的 DMA2D 完成跨度，不得与 SW CPU 时间直接求和。

#### 21.9.3 handler 加法分解

Residual 结束时打印：

```text
RESIDUAL handlerTotal=... SW=... SWpeek=... DMA2Dcpu=... bridge~=... other=...
```

其中可解释为：

```text
handlerTotal
≈ SW dispatch CPU
 + profiler SW peek overhead
 + native DMA2D dispatch CPU
 + full-frame DMA2D wire bridge CPU
 + other LVGL CPU
```

`other` 是严格按窗口总周期做差得到的剩余项，主要候选包括 animation/style 更新、layout、invalid/task creation、draw evaluator/dispatcher 管理以及其它 LVGL timer 工作。只有拿到这组实板数字后，才决定下一轮是优化 SW primitive、post-invalidate、DMA2D setup，还是 LVGL task/style 管理。

#### 21.9.4 churn 与 steady handler 分离

Stage-6 继续保留 2 秒整树 churn，同时把每次 rebuild 后**第一笔** handler 单独统计为 `post-churn`；其它 handler 记为 `steady`。这样可以判断约 78 ms 的平均值是否主要来自普通帧，还是被 14 次 churn 后重绘显著拉高。

#### 21.9.5 Stage-6 实板门禁

先回归无探针历史基线：

```text
lvgl bench opt 30
```

应继续接近 Stage4 已验证的约 `10 FPS / 78 ms handler`。

再运行：

```text
lvgl bench opt residual 30
```

Residual 模式只有同时满足以下条件才可 `PASS=1`：

- SW profiler 实际观察到 task 与非零周期；
- native DMA2D transfer 非零；
- DMA2D profile completion 与 dispatch CPU 周期非零；
- DMA2D/LCD/flush 无错误；
- 146/363 压力树经过 churn 后未缩水。

后续必须把 `RESIDUAL`、`SW`、`DMA2DPROF`、`HANDLER steady/post-churn` 四行完整真机日志交给下一轮分析；在此之前不要再猜下一个第一瓶颈。


### 21.10 Stage-7：把 Stage-6 的 `other≈91%` 拆成 animation timer 与 display refresh timer（已完成真机验证）

Stage-6 已完成真机门禁，关键数据：

```text
lvgl bench opt 30:
  10.1 FPS / 78235 us handler / PASS=1

lvgl bench opt residual 30:
  10.0 FPS / 78723 us handler / PASS=1
  handlerTotal = 23853050 us
  SWdispatch   = 1770847 us
  SWtask       = 1768105 us
  SWpeek       =   15192 us
  DMA2Dcpu     =  301203 us
  bridgeIN     =    1719 us
  other        = 21764089 us

SW task CPU breakdown:
  rounded fill = 373898 us
  border       = 258879 us
  shadow       = 893973 us
  text         = 241354 us

HANDLER:
  steady       = 289 calls / 75295 us avg
  post-churn   = 14 calls / 149494 us avg
```

因此当前结论必须更新为：

1. **SW renderer 不是剩余第一瓶颈**：全部 SW dispatch 约 `1.77 s / 303 handlers ≈ 5.84 ms/handler`；
2. **DMA2D CPU 不是剩余第一瓶颈**：约 `0.30 s / 303 ≈ 0.99 ms/handler`；
3. Stage-5B pre-clean bypass 与 256px threshold 已由真机证明无收益，不再投入优化；
4. `other = 21.76 s`，约占 handler 总 CPU 的 **91%**；
5. steady handler 已约 `75.3 ms`，所以问题不是 2 秒 churn 的偶发峰值，而在普通帧路径。

Stage-7 不改变 Stress Mixer 视觉树、对象数、动画数、DMA2D eligibility、cache policy、FULL DBUF 或真实 LCD 路径，只增强现有：

```text
lvgl bench opt residual 30
```

#### 21.10.1 使用 LVGL 9.5 public timer API 做层级计时

LVGL 9.5 暴露：

```text
lv_anim_get_timer()
lv_anim_refr_now()
lv_display_get_refr_timer()
lv_display_refr_timer()
lv_timer_set_cb()
```

Stage-7 在初始化完成后把 animation timer 与当前 display refresh timer 的 callback 换成薄 wrapper：

```text
animation timer wrapper -> lv_anim_refr_now()
display refresh wrapper -> lv_display_refr_timer(timer)
```

关闭 residual profiler 时 wrapper 不读取 DWT，只做一次直接转发；开启 residual 时分别累计 callback 的 calls/total/max cycles。该方案不访问 `lv_timer_t` private 字段，不复制 LVGL timer/animation 源码，也不修改 Pack。

#### 21.10.2 层级总账，禁止重复相加

Stage-7 新增输出：

```text
[LVGLBENCH] TIMER-SPLIT
anim calls/total/max=.../.../...us
refresh=.../.../...us
coreOther=...us
refreshOther=...us
HIERARCHICAL
```

含义：

```text
handlerTotal
≈ animationTimer
 + displayRefreshTimer
 + timerCoreOther
```

其中 `displayRefreshTimer` **包含** SW draw dispatch、DMA2D dispatch/setup/completion、draw task/object traversal、invalid-area处理与可能发生在 handler 内的 flush bridge，因此不能再与这些子项并列相加。

只在 refresh 层内部做：

```text
refreshOther
= displayRefreshTimer
 - SWdispatch
 - SWpeek
 - DMA2DdispatchCPU
 - bridgeIN
```

所以 Stage-7 可以直接回答：

- 若 `animationTimer` 占约 60~70 ms：下一阶段优先优化 363 animations 的 property/style/invalidation 更新；
- 若 `refreshOther` 占约 60~70 ms：下一阶段优先研究 FULL render 的 object traversal、draw task creation/evaluator、invalid-area/refresh core，而不是继续优化 primitive；
- 若 `timerCoreOther` 大：再检查其它 LVGL timers / timer scheduler；
- SW/DMA2D 子项继续保留，用于确保 Stage-7 wrapper 没改变 renderer 行为。

#### 21.10.3 Stage-7 实板命令

```text
status
lvgl bench opt 30
lvgl bench opt residual 30
```

先确认 stock Stage4 仍约 `10 FPS / 78 ms`；再把 residual 的 `RESIDUAL`、`TIMER-SPLIT`、`SW`、`DMA2DPROF`、`HANDLER` 五行完整交给下一轮。Residual `PASS=1` 额外要求 animation timer 与 refresh timer 都真实出现非零 calls 和 cycles。

### 21.11 Stage-8：继续拆解 animation timer 的 53 ms（历史已验证）

Stage-7 已完成真机门禁，关键结果：

```text
lvgl bench opt 30:
  10.0 FPS / 78378 us handler / PASS=1

lvgl bench opt residual 30:
  10.0 FPS / 78591 us handler / PASS=1
  handlerTotal = 23813092 us
  animation    = 16139040 us / 303 = 53264 us/handler
  refresh      =  7673256 us / 303 = 25324 us/handler
  timer core   =      796 us total
  refreshOther =  5574324 us / 303 = 18397 us/handler
  SWdispatch   =  1781644 us / 303 =  5880 us/handler
  DMA2Dcpu     =   303316 us / 303 =  1001 us/handler
```

因此新的第一瓶颈已经由实板确定：**animation timer ≈ 53.3 ms/handler，占 handler CPU 约 67.8%**。display refresh 约 25.3 ms，SW renderer 与 DMA2D CPU 只是 refresh 的子项，当前阶段禁止再次把 DMA2D/cache/shadow/text 当成第一优先级。

Stress Mixer 的 363 条 animation 可静态分解为：

```text
128 tile size
128 tile opacity
 43 tile X
 32 sprite rotation frame
 16 label X
 16 label opacity
=363
```

Stage-8 保持原命令：

```text
lvgl bench opt residual 30
```

普通 `lvgl bench opt 30` 完全不替换 exec/path callback，继续作为 Stage4 干净基线。

#### 21.11.1 Exec callback 精确分组

Residual 构建 Stress Mixer 时才把 animation exec callback 换成薄 DWT wrapper，并进一步区分：

- 96 个普通 tile 的 `lv_obj_set_size()`；
- 32 个 sprite tile 的离散 size-frame 切换；
- 96 个普通 tile 的 `lv_obj_set_style_opa()`；
- 32 个 sprite tile 的 `lv_obj_set_style_image_opa()`；
- 43 个 tile X setter；
- 32 个 sprite rotation-frame 切换；
- 16 个 label X setter；
- 16 个 label opacity setter。

只有 `LVGL_Port` 明确处于真实 animation timer wrapper 内时才累计，因此 `lv_anim_start()` 的 early-apply、2 秒 churn 的对象/animation 重建等 timer 外 callback 不会被误算到 animation timer。

#### 21.11.2 Path callback 精确分组

Residual Stress Mixer 还会把 3 类 path 换成等价薄 wrapper：

```text
lv_anim_path_ease_in_out
lv_anim_path_bounce
lv_anim_path_linear
```

wrapper 内仍调用 LVGL 9.5 原 path 函数，不改变数学结果。最终打印：

```text
ANIM-EXEC ...
ANIM-PATH ... engineOther=...
```

其中：

```text
animationTimer
≈ exec callback CPU
 + path callback CPU
 + engineOther
```

`engineOther` 包含 animation linked-list iteration、tick/update、reverse/repeat 状态机以及 LVGL 内部的并发 animation 检查等开销。

#### 21.11.3 一个必须验证的 LVGL 9.5 engine 假设

LVGL 9.5 `anim_timer()` 在每次动画 forward/reverse/repeat 新一段开始时会进入 start 处理，并调用 `remove_concurrent_anims()`；该函数遍历 animation linked list 检查同 `var + exec_cb` 的冲突。Stress Mixer 使用 363 个短周期、infinite repeat、带 reverse duration 的 animation，因此每秒会有大量半周期切换。

如果 Stage-8 实测：

```text
exec + path << 53 ms
engineOther 占绝大多数
```

则下一阶段优先验证“保持 363 animation descriptor 和视觉轨迹，但避免高频 forward/reverse completion 触发重复 O(N) linked-list conflict scan”的 stable-loop/path 方案，而不是删动画或降低对象数。

如果某一类 exec callback 本身占主要时间，则下一阶段直接优化该 setter/invalidation 路径，例如把容量型视觉状态进一步预渲染到 WB SDRAM，同时保持 363 animation 数量不缩水。

#### 21.11.4 Stage-8 实板门禁

```text
status
lvgl bench opt 30
lvgl bench opt residual 30
```

Residual `PASS=1` 除 Stage-7 原条件外，额外要求 animation exec/path 两类都观察到非零 calls 与 CPU 周期。下一轮必须提供：

```text
TIMER-SPLIT
ANIM-EXEC (两行)
ANIM-PATH
SW dispatch
DMA2DPROF
HANDLER steady/post-churn
```

在拿到这些数字前，不直接修改 363-animation benchmark 合同。

### 21.12 Stage-9：FULL-render animation invalidation batching（已完成真机验证）

Stage-8 已由项目所有者完成 30 s 真机门禁。最新同固件结果：

```text
lvgl bench opt 30:
  10.1 FPS
  handler avg = 78026 us
  PASS=1

lvgl bench opt residual 30:
  10.0 FPS
  handler avg = 78611 us
  PASS=1
  animation timer = 16165508 us / 303 = 53352 us/handler
  refresh timer   =  7652747 us / 303 = 25257 us/handler

  ANIM-EXEC total = 10887293 us
    size live      = 3822952 us
    size sprite    =  534325 us
    opa live       = 2710874 us
    opa sprite     =  898167 us
    tile X         =  988999 us
    label X        =  628871 us
    sprite rot     =  862427 us
    label opa      =  440678 us

  ANIM-PATH total = 56804 us
  engineOther     = 5221411 us
```

因此 Stage-8 已把 53.35 ms/handler animation 第一瓶颈继续拆成：

```text
exec callbacks ≈ 35.93 ms/handler
engineOther    ≈ 17.23 ms/handler
path math      ≈  0.19 ms/handler
```

exec 内最大的两组是：

```text
size setters   = (3822952 + 534325) / 303 ≈ 14.38 ms/handler
opacity setters= (2710874 + 898167 + 440678) / 303 ≈ 13.37 ms/handler
```

因此 Stage-9 **禁止继续优化 easing/path，也不把 DMA2D/cache/shadow/text重新当第一瓶颈**。

#### 21.12.1 Stage-9 核心假设：FULL render 下 per-object invalidation bookkeeping 是冗余管理成本

当前 display 固定使用：

```text
LV_DISPLAY_RENDER_MODE_FULL
FULL double buffer
240x320 RGB565
```

FULL mode 的基本语义是：只要本刷新周期存在任意 invalid area，最终整屏都会重绘。Stress Mixer 每次 animation timer 又会执行约 300 次动画 callback，其中大量调用：

```text
lv_obj_set_size()
lv_obj_set_style_opa()
lv_obj_set_style_image_opa()
lv_obj_set_x()
lv_image_set_src()
```

这些 setter 每个都可能做一次或多次 object/display invalidation bookkeeping，但最终仍只得到同一个 full-frame refresh。因此 Stage-9 新增一个 **只对 FULL render 生效** 的 animation invalidation batch：

```text
animation timer enter
        ↓
确认 display=FULL 且 invalidation 原本 enabled
        ↓
lv_display_enable_invalidation(display, false)
        ↓
lv_anim_refr_now()
  ├─363 条 LVGL animation descriptor 全部继续存在
  ├─原 duration/delay/reverse/repeat/path 全部不变
  ├─原 exec callback 全部照常执行
  ├─style/layout/object state 仍正常更新
  └─只是 suppress 此期间的 invalid-area bookkeeping
        ↓
lv_display_enable_invalidation(display, true)
        ↓
lv_obj_invalidate(active_screen) 一次
        ↓
display refresh timer
```

这不是“减少动画”或“降低刷新内容”，而是利用当前 FULL-render 合同，把同一 animation pass 中高度重复的 invalidation 合并为一次全屏 invalidation。

如果未来切换到 `PARTIAL` / `DIRECT`，该优化**禁止自动沿用**。实现会运行时检查 `lv_display_get_render_mode()`；不是 FULL、display 不存在、active screen 不存在或 invalidation 原本已被其它 owner 关闭时，立即回退 stock `lv_anim_refr_now()` 并增加 fallback 计数。

#### 21.12.2 新的无探针 A/B 命令

Stage-9 新增：

```text
lvgl bench opt invbatch 30
```

它保持：

```text
146 objects
363 animations
2 s churn
Stage-4 sprite rotation
LVGL 9.5 stock DMA2D eligibility/cache policy
FULL DBUF
DMA2D wire bridge
SPI5 80 Mbit/s
真实 ST7789 present
无 residual DWT callback profiler
```

唯一新增策略是 animation invalidation batching，因此应直接与：

```text
lvgl bench opt 30
```

比较 FPS / handler avg。

benchmark 会额外打印：

```text
ANIM-INV-BATCH calls/fullInvalidate/fallback=.../.../...
```

`PASS=1` 强制要求：

```text
calls > 0
fullInvalidate == calls
fallback == 0
```

防止优化未命中却被误判为有效。

#### 21.12.3 Stage-9 hierarchical 诊断命令

新增：

```text
lvgl bench opt invprof 30
```

它在 `invbatch` 基础上同时开启 Stage-8 residual profiler，因此仍输出：

```text
RESIDUAL
TIMER-SPLIT
ANIM-EXEC
ANIM-PATH
SW dispatch
DMA2DPROF
HANDLER
```

这组数据用于回答：

1. batched invalidation 是否直接降低 `size/opacity/x/sprite` exec callback CPU；
2. `engineOther` 是否也随 invalidation 合并下降；
3. animation timer 降低后，refresh 是否维持约 25 ms，还是出现新的 dominant residual；
4. clean `invbatch` 与带 profiler `invprof` 的差异是否仍保持在小范围。

#### 21.12.4 产品默认与下一轮门禁

Stage-9 在未取得真机收益前**不升为普通 Demo 产品默认**。当前正常 Demo 与历史：

```text
lvgl bench opt 30
```

仍保持 Stage-4 sprite + LVGL stock DMA2D + stock invalidation 语义。

下一轮真机顺序：

```text
status
lvgl bench opt 30
lvgl bench opt invbatch 30
lvgl bench opt invprof 30
status
```

重点回传：

```text
DONE / handler / FPS
ANIM-INV-BATCH
TIMER-SPLIT
ANIM-EXEC
ANIM-PATH
HANDLER steady/post-churn
```

若 `invbatch` 明显降低 handler 且 `PASS=1`，下一阶段再决定是否把 batching 升为普通 Stress Demo 默认，并继续处理剩余 `engineOther`。若收益接近 0，则立即撤回该假设，不再围绕 invalidation 继续优化。

#### 21.12.5 Stage-9 真机最终结果（2026-08-29，覆盖 21.12.4 的“待验证”状态）

项目所有者已经完成同固件 30 s A/B，Stage-9 正式通过：

```text
lvgl bench opt 30:
  FPS avg/min/max = 10.1 / 7.7 / 11.2
  handler avg     = 78236 us
  PASS            = 1

lvgl bench opt invbatch 30:
  FPS avg/min/max = 18.9 / 15.3 / 20.8
  handler avg     = 33816 us
  handler CPU     = 64.1%
  ANIM-INV-BATCH  = 569 / 569 / 0
  PASS            = 1

lvgl bench opt invprof 30:
  FPS avg          = 18.7
  handler avg      = 34146 us
  animation timer  = 6083063 us / 566 = 10747 us/handler
  refresh timer    = 13242342 us / 566 = 23396 us/handler
  refreshOther     = 9262193 us / 566 = 16364 us/handler
  SW task CPU      = 3391579 us / 566 = 5992 us/handler
  DMA2D CPU        = 554658 us / 566 = 980 us/handler
  PASS             = 1
```

因此 invalidation batching 将无 profiler handler 从 `78.236 ms` 降至 `33.816 ms`（约 `-56.8%`），FPS 从 `10.1` 提升至 `18.9`（约 `1.87x`）。146 objects、363 animations、2 s churn、FULL DBUF、真实 ST7789 present 均保持完整。

Stage-9 后瓶颈已经转移到 display refresh。`invprof` 每帧约有：

```text
SW tasks ~= 110224 / 566 ~= 195 / handler
  rounded fill ~= 82 / handler
  border       ~= 64 / handler
  shadow       ~= 32 / handler
  text         ~= 17 / handler

DMA2D transfers ~= 26602 / 566 ~= 47 / handler
```

所以后续禁止重新把 animation invalidation 当第一瓶颈；Stage-10 直接针对 refresh 内大量 round/border/shadow SW task 与 draw-task 管理成本。

### 21.13 Stage-10：96 个 styled tile 预渲染为 WB-SDRAM ARGB8888 image（已完成真机验证）

#### 21.13.1 目标与实验边界

Stage-10 保留已经真机验证有效的 Stage-9 animation invalidation batching，同时只替换 Stress Mixer 中 **96 个非旋转 tile** 的绘制表示：

```text
原路径（每个非旋转 tile）：
  live lv_obj
    -> rounded fill SW task
    -> optional border SW task
    -> optional shadow SW task

Stage-10：
  offline LVGL SW renderer
    -> ARGB8888 immutable frame in WB SDRAM
    -> runtime variable-image task
    -> native STM32 DMA2D image/blend fast path when eligible
```

另外 32 个旋转 tile 继续使用 Stage-4 rotation sprite；16 个 label 继续走真实 LVGL text renderer。因此场景合同仍严格保持：

```text
146 objects
363 LVGL animation descriptors
32 rotation sprite tiles
96 styled image tiles
16 live labels
2 s Stress tree churn
FULL DBUF
native DMA2D + wire bridge
SPI5 80 Mbit/s
真实 ST7789 present
```

Stage-10 **不减少对象、不减少 animation、不关闭 shadow/border/round 的视觉效果**；这些样式只是从“每帧 SW 重画”变成“一次预渲染、运行期 image blend”。

#### 21.13.2 atlas 设计与 SDRAM ownership

96 个非旋转 tile 的静态样式由原 tile index 唯一决定：fill color、radius、optional 1 px white border、optional shadow color/width/opa 均不随时间变化；动画只改变 size、opacity、X。因此为每个 tile 建立 8 个 size frame（5..12 px）：

```text
96 styles
x 8 sizes
= 768 frames
```

为避免固定透明大画布增加 DMA2D 像素量，每帧的 image descriptor 使用**实际视觉任务范围**：

```text
no-shadow tile:
  descriptor w/h = size = 5..12 px

shadow tile:
  original live task _real_area 使用 shadow_width=7 向四周扩展
  descriptor w/h = size + 14 = 19..26 px
  runtime image x/y 同步减 7 px
```

底层静态存储槽统一按最大 `26 x 26 x ARGB8888` 分配，stride 固定 `26*4=104 B`，但 descriptor `w/h` 使用上述实际 extent。这样不会把无 shadow tile 人为变成 26x26 DMA2D task。

像素容量：

```text
96 * 8 * 26 * 26 * 4
= 2,076,672 B
~= 1.98 MiB
```

此外还有 768 个 `lv_image_dsc_t` descriptor。pixel atlas 和 descriptor 均使用：

```text
MEM_SDRAM_CACHED
-> 20 MiB WB SDRAM
```

不新增 DTCM / AXI SRAM / SRAM1~4 大对象。atlas 首次建立完成后调用 `LVGL_Port_RegisterImmutableDma2dSource()`，执行唯一一次 WB Clean 并注册为 immutable；随后运行期不修改像素。

现有 `LVGL_PORT_DMA2D_IMMUTABLE_MAX_RANGES=4`，Stage-4 rotation atlas 与 Stage-10 styled-tile atlas 可同时独立注册。

#### 21.13.3 预渲染必须使用 LVGL 9.5 自己的 SW renderer

Stage-10 不实现一套近似圆角/阴影算法，而是在 benchmark window 之前，直接调用当前 LVGL 9.5 的：

```text
lv_draw_sw_box_shadow()
lv_draw_sw_fill()
lv_draw_sw_border()
```

目标 buffer 为 ARGB8888。这样缓存视觉语义来自与 live tile 相同的 LVGL SW renderer，而不是项目自定义近似算法。

因此源码加入编译期合同：

```text
LV_USE_DRAW_SW == 1
LV_DRAW_SW_SUPPORT_ARGB8888 == 1
LV_DRAW_SW_COMPLEX == 1
```

任何未来 LVGL 配置若不再满足这三个条件，Stage-10 必须在编译期拒绝，而不能生成错误 atlas 后继续 benchmark。

#### 21.13.4 动画语义

96 个 styled tile 仍然保留原动画数量和轨迹：

```text
size animation:
  原 live: lv_obj_set_size(square)
  Stage-10: 根据 5..12 px 最近 size bucket 切换预渲染 descriptor

opacity animation:
  原 live: lv_obj_set_style_opa()
  Stage-10: lv_obj_set_style_image_opa()

X animation:
  保留原 lv_obj_set_x() 轨迹
  shadow tile 仅把静态 base X 减 7，使 image body 中心与原 object body 对齐
```

32 个 rotation sprite 的 size/opacity/rotation 逻辑不变。363 条 animation descriptor 计数必须继续通过完整性门禁。

#### 21.13.5 新 benchmark 命令

Stage-10 新增干净 A/B：

```text
lvgl bench opt invbatch 30
  -> Stage-9 已验证基线
  -> 32 rotation sprite + 96 live styled tile
  -> invalidation batching

lvgl bench opt tiles 30
  -> Stage-10 clean A/B
  -> 32 rotation sprite + 96 styled image tile
  -> invalidation batching
  -> stock LVGL 9.5 DMA2D policy
  -> 无 residual profiler

lvgl bench opt tileprof 30
  -> Stage-10 + Stage-8/7/6 hierarchical residual profiler
```

`tiles` / `tileprof` 的 PASS 额外要求：

```text
LVGL_Demo_IsBenchmarkTileSpriteEnabled() == 1
LVGL_Demo_IsTileSpriteCacheReady() == 1
Stage-9 batch calls > 0
fullInvalidate == batchCalls
fallback == 0
```

缓存是在 benchmark 起始基线 snapshot / 30 s 计时窗口之前生成，因此约 1.98 MiB atlas 的一次性离线生成成本不计入 FPS/handler A/B。

benchmark 会打印：

```text
TILE-SPRITE nonrot=96 frames=768 storage=26x26-max ARGB8888 atlas=2076672B cacheReady=1 enabled=1
```

#### 21.13.6 Stage-10 真机判据

推荐顺序：

```text
status
lvgl bench opt invbatch 30
lvgl bench opt tiles 30
lvgl bench opt tileprof 30
status
```

首要比较：

```text
Stage-9 invbatch:
  18.9 FPS
  33816 us handler

vs

Stage-10 tiles:
  FPS / handler
```

`tileprof` 最关键的预期结构变化不是预设某个 FPS，而是验证绘制路径真的发生转换：

```text
SW rounded-fill task count -> 应大幅下降
SW border task count       -> 应接近 0（仅非 tile 其它对象若产生则保留）
SW shadow task count       -> 应接近 0
SW text task count         -> 继续保留约 label 对应水平
DMA2D IMAGE/BLEND count    -> 明显上升
```

如果上述 task 结构变化成立但 handler/FPS 无收益，说明“减少 SW primitive/task 数”不是 refreshOther 的主因，下一阶段应转向 refresh task-list/evaluator/dispatch 或 image decoder 管理成本；不得继续无依据扩大 sprite atlas。

如果 `tiles` 明显优于 `invbatch`，再根据 `tileprof` 判断新 dominant 是 animation engineOther、image/DMA2D scheduling、text 还是 refresh core，并决定是否把 styled-tile cache 升为普通 Demo 默认。

Stage-10 已完成真机验证；96-tile style atlas 继续保留为 benchmark/后续优化资源，普通 Demo 产品态暂不默认开启。

#### 21.13.7 Stage-10 真机结果（2026-08-28）

Stage-10 已完成同板 30 s 真机 A/B，结果如下：

```text
Stage-9 invbatch:
  19.0 FPS
  33498 us handler
  churn avg/max = 73611/74452 us

Stage-10 tiles:
  21.1 FPS
  28945 us handler
  churn avg/max = 53820/54678 us

Stage-10 tileprof:
  20.8 FPS
  29427 us handler
  churn avg/max = 53292/53721 us
```

因此 clean `tiles` 相比同轮 `invbatch`：

```text
handler: 33498 -> 28945 us  (-13.59%)
FPS:       19.0 -> 21.1     (+11.1%)
```

`tileprof` 同时证明 Stage-10 的绘制路径确实按设计转换：

```text
SW rounded fill = 0
SW border       = 0
SW shadow       = 0
SW text         = 10598 / 629 ~= 16.85 task/handler

native DMA2D transfers = 81141 / 629 ~= 129.0 / handler
R2M                   = 629 / 629   = 1 / handler
BLEND                 = 80512 / 629 = 128 / handler
```

也就是说 128 个 tile 已经全部成为 native DMA2D image/blend task；运行期仍保留真实 label text。

新的 dominant 不再是 SW round/border/shadow，而是 **128 个 LVGL image task/handler 的 image setup + draw-task/evaluator/dispatch 管理**：

```text
DMA2D image setup = 2024857 us / 629 ~= 3.22 ms/handler
refreshOther      = 9085593 us / 629 ~= 14.45 ms/handler
steady handler    = 28106 us
```

因此后续不得重新把 SW shadow/border/round 当第一瓶颈。Stage-11 直接针对“128 个独立 LVGL image task”做 task-collapse A/B。

### 21.14 Stage-11：128 tile DMA2D batch compositor -> 1 个 LVGL image task（历史中间版）

#### 21.14.1 目标

Stage-11 保留 Stage-9 invalidation batching 和 Stage-10 两套 sprite atlas，不再改变 tile 视觉资源；只改变 **128 个 tile 的提交方式**：

```text
Stage-10 refresh:
  128 tile objects
    -> 128 LVGL image draw tasks
    -> 128 decoder/evaluator/dispatch/setup paths

Stage-11:
  128 tile objects/animation states remain alive
    -> animation tick 完成后直接 DMA2D 合成到 240x320 ARGB8888 layer
    -> root DRAW_MAIN 只提交 1 个 full-screen variable-image task
    -> labels 仍由 LVGL 正常绘制在 layer 之上
```

目标是减少 LVGL image task allocation、decoder/evaluator、task-list dependency scan 与 native image setup 次数；**不是减少对象、动画或视觉效果**。

#### 21.14.2 对象 / animation 合同不变

Stage-11 仍保留：

```text
146 objects
363 LVGL animation descriptors
128 tile objects
16 live labels
2 s churn
FULL DBUF
native LVGL DMA2D + wire bridge
SPI5 80 Mbit/s
真实 ST7789 present
```

128 个 tile object 在 batch 模式下仅增加 `LV_OBJ_FLAG_HIDDEN`，因此 refresh 不再为它们创建 128 个 image task；对象本身、user-data、animation target 和 callback 全部继续存在。

animation timer 仍先执行原 363 条 animation。Stage-11 只在所有 animation callback 结束后读取 tile 当前 image descriptor / position / opacity，再做合成。

#### 21.14.3 必须在合成前强制一次 layout update

LVGL 9.5 的 `lv_obj_set_x()` / size/style 更新会把 layout 标记为 dirty，而 `lv_obj_get_coords()` 读取的是当前缓存的 `obj->coords`；这些坐标通常在后续 redraw/layout 时才刷新。

Stage-11 的 compositor 位于 **animation timer 末尾、display refresh 之前**，因此不能直接读取旧 coords。当前实现严格执行：

```text
lv_anim_refr_now()
    ↓
lv_obj_update_layout(s_root)   // 每 tick 仅一次
    ↓
读取 128 个 tile 的最终 coords/src/opa
    ↓
DMA2D batch compose
    ↓
display refresh
```

禁止对 128 个 tile 分别调用 layout update。一次 root layout update 的 CPU 成本会自然落在 animation timer / engineOther 中，由 `batchprof` 真机数据判断是否值得。

#### 21.14.4 batch layer 与 DMA2D ownership

新增一张：

```text
240 x 320 x ARGB8888
= 307200 B
MEM_SDRAM_WT
```

作为每帧可变 batch layer。它不是 immutable cache；每 animation tick 由 DMA2D 重新生成：

```text
1 x transparent ARGB8888 R2M clear
128 x ARGB8888 -> ARGB8888 M2M_BLEND
```

128 个 source 继续来自 Stage-4/Stage-10 的 immutable WB-SDRAM atlas。direct compositor 在 animation timer 中同步持有 DMA2D；此时 native LVGL refresh 尚未开始，因此不会与 LVGL DMA2D draw-unit 并发抢占。

compositor 只在 `LVGL_Port` 内直接操作 DMA2D，仍保持 LCD wire bridge 与 LVGL render 的分时 ownership 合同。

#### 21.14.5 root 只提交一个 full-screen image task

合成完成后，root 的 `LV_EVENT_DRAW_MAIN` callback 使用 `lv_draw_image()` 提交一张 full-screen ARGB8888 variable image。draw descriptor 显式设置：

```text
dsc.base.layer = current draw layer
dsc.base.obj   = root
dsc.src        = batch layer descriptor
```

这是必需的：当前 LVGL 9.5 DMA2D image evaluator 会读取 draw descriptor 的 layer color format；禁止依赖未初始化的 `base.layer`。

root image 提交后，16 个 label child 继续按正常 LVGL 顺序绘制在 batch layer 之上。

#### 21.14.6 Stage-11 benchmark 命令

```text
lvgl bench opt tiles 30
  -> Stage-10 已验证 clean baseline
  -> Stage-9 batching + 128 independent LVGL tile image tasks

lvgl bench opt batch 30
  -> Stage-11 clean A/B
  -> Stage-9 batching + direct 128-sprite compositor + 1 LVGL tile image task
  -> 无 residual profiler

lvgl bench opt batchprof 30
  -> Stage-11 + residual/timer/animation profiler
```

Stage-11 PASS 额外要求：

```text
batch compositor enabled/ready
batch compose calls > 0
batch errors == 0
batch compose calls == animation invalidation batch calls
clear transfers == compose calls
blend transfers == compose calls * 128
146 objects / 363 animations / churn integrity 全部继续通过
```

日志新增：

```text
TILE-BATCH calls/clear/blend/pix=... err=...
cpu avg/max=...us waitAvg=...us
layer=240x320 ARGB8888=307200B
hiddenTiles=128
lvglTileImageTasks=1
```

注意：`TILE-BATCH cpu` 当前只统计 `LVGL_Port_Dma2dComposeArgb8888()` 的 direct DMA2D compose CPU/wait，不包含其前面的单次 `lv_obj_update_layout(s_root)`；后者继续归入 animation timer/engineOther，避免把层级总账重复相加。

#### 21.14.7 Stage-11 真机判据

推荐：

```text
status
lvgl bench opt tiles 30
lvgl bench opt batch 30
lvgl bench opt batchprof 30
status
```

Stage-11 的首要成功条件不是预设某个 FPS，而是确认 task-collapse 真实发生：

```text
TILE-BATCH PASS gate 全部成立
native LVGL DMA2D image/blend task 数从约 128 / handler 大幅下降到约 1 / handler
SW text 仍保留
146 objects / 363 animations 不变
```

direct compositor 自己的 1 clear + 128 blend transfer **不会**计入 native LVGL DMA2D `xfer`，而由 `TILE-BATCH` 单独统计；因此不能把两个计数直接相加比较 CPU task 开销。

如果 `batch` 明显优于 `tiles`，说明 Stage-10 后的 refreshOther 很大部分确实来自 128 个独立 image task 的 LVGL 管理成本；下一阶段再决定是否减少 direct compositor 的 128 次 DMA2D setup（例如 region batching / CPU-built command strategy）。

如果 `batch` 不优于 `tiles`，则说明把 128 次 native image task 移到 animation tick 的同步 direct compositor 没有净收益，应保留 Stage-10，不得为了“架构更漂亮”强推 Stage-11。

Stage-11 在获得真机 A/B 前仍只作为 benchmark 路径，普通 Demo 产品态不默认开启。


---

## 21.15 Stage-12：Direct-RGB565 compositor + MAX scheduler/animation path（2026-08-29）

### 21.15.1 Stage-11 真机结果已确认

本轮优化必须以最新真机数据为依据，禁止再引用 Stage-10 之前的性能上限：

```text
Stage-10 tiles:
  21.0 FPS
  29105 us handler

Stage-11 batch:
  29.0 FPS
  128 hidden tile states
  1 clear + 128 ARGB8888 blends -> 240x320 ARGB8888 layer
  compositor cpu avg = 3644 us
  wait avg = 3540 us
  PASS=1

Stage-11 batchprof:
  28.6 FPS
  animation timer ~= 14.17 ms/tick
  display refresh ~= 6.45 ms/tick
  animation engineOther ~= 9.09 ms/tick
  native LVGL DMA2D ~= 2 full-frame transfers/refresh
  handler/poll count reached millions because the super-loop called lv_timer_handler() unconditionally
```

Stage-11 证明 task collapse 有明显收益；但它同时暴露两个新上限：

1. 307200 B ARGB8888 batch layer 每帧先 clear/compose，随后又被 LVGL full-screen blend 到 RGB565，存在重复的全屏内存流量；
2. LVGL 9.5 的 animation timer 和 display refresh timer 都由 `LV_DEF_REFR_PERIOD` 创建。当前工程未覆盖该值，因此 Stage-11 已经接近默认约 30 FPS 的 scheduler ceiling，而不是 SPI5 80 Mbit/s 的物理上限。

### 21.15.2 `direct`：删除中间全屏 ARGB8888 layer 的运行期读写

新增：

```text
lvgl bench opt direct 30
lvgl bench opt directprof 30
```

视觉/压力合同继续保持：

```text
146 objects
363 LVGL animations
2 s full tree churn
FULL DBUF
32 Stage-4 rotation sprites
96 Stage-10 styled sprites
16 real LVGL labels
SPI5 = 80 Mbit/s
real ST7789 present
```

128 个 tile 对象仍然 hidden，animation callback 仍更新它们的 image source / position / opacity。animation timer 末尾只执行：

```text
lv_obj_update_layout(root) once
    -> snapshot 128 sprite commands
```

不再执行 Stage-11 的：

```text
full ARGB8888 clear
128 blend -> ARGB8888 layer
```

root 仍提交 1 个 synthetic full-screen image task 作为 **LVGL z-order/dependency marker**。DMA2D draw-unit dispatch 识别该 marker 后，不读取 marker 的 307200 B 像素，而是在这个正确的 task 顺序点执行：

```text
background task already complete
    -> 128 x ARGB8888 sprite M2M_BLEND
    -> current FULL RGB565 WT draw buffer
    -> one full-buffer post-DMA invalidate
    -> marker task FINISHED
    -> label SW tasks continue
```

因此 Stage-12 `direct` 删除的是运行期中间 layer 的 clear + final full-screen layer blend，而不是删除 sprite、shadow、border、round 或 animation。

Direct PASS 必须证明：

```text
direct marker tasks > 0
direct errors == 0
direct blends == marker tasks * 128
direct compositor enabled/ready
146 objects / 363 animations / churn integrity continue PASS
```

> Stage-12 真机说明：marker 属于 display refresh tick，而 `ANIM-INV-BATCH calls` 属于 animation tick。
> 在 16 ms 高速 timer 和真实 LCD backpressure 下二者不是严格 1:1，因此后续 PASS **不得**再比较
> marker 与 animation-batch call 数；`err==0 + blend==marker*128 + compositor enabled/ready` 才是正确硬门禁。

新增日志：

```text
DIRECT-RGB565 marker/blend/pix=...
err=...
cpu avg/max=...us
waitAvg=...us
inval total/avg=...us
no-ARGB8888-layer
```

### 21.15.3 `max`：向硬件/显示链真实极限推进

新增：

```text
lvgl bench opt max 30
lvgl bench opt maxprof 30
```

`max` = `direct` + 以下三项；每一项都必须有硬门禁/恢复路径。

#### A. validated animation fast-restart

LVGL 9.5 `anim_completed_handler()` 在每次 reverse/repeat segment 完成时把 `start_cb_called=0`；下一次 segment 开始时 `anim_timer()` 会再次执行 `resolve_time()` 和 `remove_concurrent_anims()`。后者线性遍历整个 animation list。

Stress Mixer 363 条 animation 的合同固定为：

```text
var != NULL
exec_cb != NULL
custom_exec_cb == NULL
start/completed/deleted/get_value callback == NULL
repeat == LV_ANIM_REPEAT_INFINITE
reverse_duration != 0
not paused
early_apply == true
path_cb != NULL
完整 list count == 363
```

只有整条链表全部满足以上条件时，Stage-12 才在每次 stock `lv_anim_refr_now()` 完成后重新 arm `start_cb_called=1`，跳过未来 segment restart 的冗余 concurrent-animation 扫描。任何一项不满足立即 fallback；benchmark `PASS` 要求 fallback=0。

该优化**不替换 LVGL animation engine**：act_time、path、exec callback、reverse value swap、duration swap、repeat/reverse delay 等仍由 stock LVGL 9.5 处理。

#### B. lv_timer_handler deadline gating

Stage-11 真机出现数百万次 handler / DMA2D busy poll，因为应用 super-loop 原来每次都无条件调用 `lv_timer_handler()`。

LVGL 9.5 的 `lv_timer_handler()` 返回“距离下一个 timer ready 的毫秒数”。`max` 会保存该 deadline，在到期前跳过空 handler；LCD pending flush 仍在每次 `LVGL_Port_Service()` 入口推进，不受 gating 限制。

新增日志：

```text
TIMER-GATE runs/skips/lastWait=...
```

#### C. 16 ms animation/display timer cadence

LVGL 9.5.0 源码明确：

```text
lv_anim_core_init(): lv_timer_create(anim_timer, LV_DEF_REFR_PERIOD, ...)
lv_display_create(): lv_timer_create(lv_display_refr_timer, LV_DEF_REFR_PERIOD, ...)
```

Stage-11 已经达到约 29 FPS，因此默认 refresh period 本身成为明显 scheduler ceiling。`max` benchmark 临时设置：

```text
animation timer = 16 ms
display refresh timer = 16 ms
```

这不会改变 animation duration/reverse duration 的毫秒语义，只提高采样/刷新频率，使硬件链路有机会继续向 60 FPS 级别逼近。

退出/失败/手工 stop 后必须恢复：

```text
LV_DEF_REFR_PERIOD
```

普通 Demo 不永久改变 LVGL timer cadence。

新增日志：

```text
TIMER-RATE anim/refr=16ms/16ms default=LV_DEF_REFR_PERIOD
```

### 21.15.4 推荐 Stage-12 真机顺序

```text
status
lvgl bench opt batch 30
lvgl bench opt direct 30
lvgl bench opt directprof 30
lvgl bench opt max 30
lvgl bench opt maxprof 30
status
```

判断优先级：

1. `direct` vs `batch`：判断删除中间 ARGB8888 full-screen layer 的纯 DMA2D/内存流量收益；
2. `max` vs `direct`：判断 animation concurrent-scan + scheduler ceiling 的剩余收益；
3. `maxprof`：只用于定位下一残余，不作为无探针最高 FPS 数字。

在 `max` 仍明显低于 SPI5 full-frame 物理上限之前，后续优化继续只追毫秒级大项；已经由实板证伪的 cache pre-clean、256px threshold 不得重新作为第一优先级。


### Stage12 Build Fix1 — LVGL 9.5 draw-task state compatibility

ArmClang 6.24 target build exposed that LVGL 9.5.0 `lv_draw_task_state_t` does **not** define `LV_DRAW_TASK_STATE_FAILED`; the available lifecycle states end at `LV_DRAW_TASK_STATE_FINISHED`. Stage12's two synthetic Direct-RGB565 marker dispatch branches therefore always release the marker as `FINISHED` after the synchronous compositor returns. A compositor failure is still recorded by `direct_rgb565_errors` / the Stage12 DIRECT-RGB565 `err` counter and causes the benchmark PASS gate to fail. This prevents scheduler deadlock while preserving explicit failure detection. No CubeMX, clock, MPU, SDRAM, SPI5, scatter, or Keil project setting changed in this fix.

## 21.16 Stage-12 真机结论与 Stage-13 Ultra Animation Engine

Stage-12 Fix1 真机结果：

```text
batch      27.9 FPS
direct     29.2 FPS   direct cpu/wait ~= 1.90/1.71 ms
max        37.5 FPS   handler ~= 8.85 ms
maxprof    37.4 FPS   PASS 门禁旧逻辑误报 0，但 direct err=0、blend=marker*128、anim-fast fallback=0
```

`maxprof` 进一步确认：

```text
animation timer total ~= 5.01 ms/tick
  exec callbacks       ~= 0.99 ms/tick
  path callbacks       ~= 0.20 ms/tick
  generic engineOther  ~= 3.83 ms/tick

display refresh total  ~= 3.89 ms/tick
direct compositor      ~= 1.90 ms/marker
```

因此 Stage-13 不再继续微调 cache/threshold，而是保留全部 363 个真实 `lv_anim_t` descriptor，
针对 Stress Mixer 已经实板验证稳定的固定合同实现一个专用单遍 animation worker。

### 21.16.1 `ultra` 合同

新增：

```text
lvgl bench opt ultra 30
lvgl bench opt ultraprof 30
```

`ultra` 继承：

```text
Stage12 Direct-RGB565
Stage9 FULL invalidation batching
16 ms animation/display timer cadence
timer deadline gating
146 objects / 363 animations / 2 s churn
```

但不再调用 stock `lv_anim_refr_now()` + Stage12 的第二遍 fast-restart scan。只有完整 animation list
满足以下合同才启用专用 worker：

```text
count == 363
var != NULL
exec_cb != NULL
custom/start/completed/deleted/get_value callbacks == NULL
repeat == LV_ANIM_REPEAT_INFINITE
duration > 0
reverse_duration > 0
repeat_delay == 0
reverse_delay == 0
not paused
early_apply == true
path_cb != NULL
```

专用 worker 仍逐条调用**原 `path_cb` 和原 `exec_cb`**，并直接更新原 `lv_anim_t` 的 `act_time`、
`current_value`、reverse state、start/end value 和 duration/reverse_duration。它只删除通用 LVGL engine
为 pause/delete/custom callback/list mutation/concurrent replacement 准备的防御路径，并把 stock `lv_tick_elaps()` + `last_timer_run = lv_tick_get()` 的每-animation 两次 tick 读取
收敛为每个 animation tick 一次。

为避免每 16 ms 再做一次 363 条安全扫描，Stage-13 使用 LVGL 自己的 `anim_list_changed`：

- steady tick：一遍 animation list；
- 2 s churn 重建后：检测到 list changed，重新验证一次完整 363 条合同；
- 任意合同不匹配：该 tick fallback stock worker，并使 benchmark PASS=0。

Stage-13 completion 路径还必须精确保持 LVGL 9.5 的零-delay reverse 细节：forward→reverse 时 stock 会把 `act_time` 设为 `-reverse_delay`（本项目为 0），因此丢弃该 tick 的 overshoot；reverse→forward 时才保留 over-time。Ultra worker 已按这一非对称行为实现，避免为了性能引入几毫秒级动画相位偏差。

新增日志：

```text
ANIM-ULTRA ticks/revalidate/fallback/seen=...
```

PASS 要求：

```text
ticks > 0
revalidate > 0
fallback == 0
seen == revalidate * 363
```

### 21.16.2 Stage-12 PASS 门禁修正

真机证明旧门禁有两个实验设计错误：

1. Direct marker 是 refresh tick，animation batching 是 animation tick，不能要求二者调用数近似相等；
2. `TIMER-GATE skips==0` 在真实 LCD flush/backpressure 下是合法状态：deadline 到期前 service 可能一直被
   pending flush/LCD ownership 挡在 timer gate 之前。只要 gate 有真实 `runs>0`，`skips` 仅作为诊断值。

Stage-13 已修正这两个 PASS 条件；不得把 Stage-12 的 `PASS=0` 误解为 Direct/MAX 硬件路径失败。

---

## 21.17 Stage14 — one-deep LCD wire pipeline (2026-08-29)

Stage13 real-board validation closed successfully:

- `lvgl bench opt max 30`: 37.7 FPS, handler 8.678 ms, PASS=1.
- `lvgl bench opt ultra 30`: 39.2 FPS, handler 7.271 ms, PASS=1.
- `ultraprof`: animation total 4.662 s / 1173 ticks, refresh 4.541 s / 1173 ticks,
  `engineOther=3.360 s`; Direct-RGB565 compositor stays ~1.891 ms/marker and all 363 real animations
  remain validated (`fallback=0`).

At this point the measured maximum (~41.5 FPS) matches the serialized critical path surprisingly well:
roughly 7.3 ms LVGL/CPU + 1.7 ms full-frame wire bridge + 15.36 ms raw SPI5 pixel time. The next
large optimization therefore is no longer another draw primitive; it is present-pipeline ownership.

### Stage14 ownership contract

The LCD BSP already owns two full-screen wire-order RGB565 framebuffers. Stage14 uses them as a strict
one-deep producer/consumer queue:

1. SPI5 DMA may own wire framebuffer A.
2. After LVGL native/direct rendering has completed, DMA2D may byte-swap/copy the next LVGL RGB565 frame
   into free wire framebuffer B **while SPI5 is still reading A**.
3. Once B is fully converted, the LVGL source draw buffer is released immediately (`flush_ready`). B is
   immutable and queued; CPU/DMA2D must not write it.
4. When A finishes, `LCD_Service()` releases A and immediately starts the already prepared B transaction.
5. The following LVGL frame can then bridge into the newly released A while SPI sends B.

Queue depth is exactly one because there are exactly two LCD internal framebuffers. No third full-screen
buffer is added and no DTCM/AXI/D2 SRAM allocation is introduced. `LCD_IsFrameBufferInUse()` treats both
active and queued wire framebuffers as owned.

On any active SPI/DMA fault, a prepared queued frame is dropped and ownership is released; the existing LCD
error counter still makes the benchmark fail. Normal interrupt policy remains unchanged: IRQ callbacks only
publish DONE/ERROR and the cooperative `LCD_Service()` performs state transitions and queued auto-start.

New benchmark modes:

```
lvgl bench opt pipe 30
lvgl bench opt pipeprof 30
```

Both inherit Stage13 Ultra + Direct-RGB565 + 16 ms anim/refr cadence. `pipeprof` additionally enables residual
profiling. Stage13 `ultra` remains unchanged for clean A/B.

Required Stage14 proof line:

```
[LVGLBENCH] WIRE-PIPE accept busy/idle=... queuedStart=... queueFull=... deferred=... drop=0 depth=1 buffers=2 overlap=DMA2D-bridge+SPI5
```

PASS requires pipeline enabled, at least one bridge accepted while SPI was busy, at least one queued frame
auto-started, and zero queued-frame drops. Queue-full/deferred counts are diagnostic and may be non-zero when
LVGL has already rendered one frame beyond the single queued wire slot.

The long-term hardware contract is unchanged: CPU 480 MHz, FMC kernel 280 MHz, SDRAM ~140 MHz, SPI5 80 Mbit/s,
8 MiB LVGL WT + 20 MiB WB + 4 MiB DMA NC SDRAM, and the existing CubeMX/Keil/scatter ownership.


## Stage-15 SPI5 EOT DMA phase chaining（2026-08-29）

### Stage-14 真机结论

Stage-14 wire pipeline 已被实板证明 **ownership 正确但吞吐没有提升**：

- `ultra 30`: 约 `39.1 FPS`, handler `~7.3 ms`；
- `pipe 30`: 约 `39.1 FPS`, `WIRE-PIPE accept busy > 0`, `queuedStart > 0`, `drop=0`；
- 因此瓶颈不是 wire framebuffer queue，而是 SPI5 多段事务本身存在 cooperative service 空洞。

当前一帧 153600 B 像素在 80 Mbit/s 下纯 wire time 约 15.36 ms，但实测 1174 帧 / 30 s 对应约
25.5 ms/frame。驱动把整帧拆成 5 个 CASET/RASET/RAMWR command/data DMA phase + 3 个 pixel chunk；
Stage-14 默认每个 EOT 只发布 mailbox，下一 phase 必须等 `LCD_Service()`。当 LVGL steady handler 本身约
7 ms 时，SPI phase 之间会产生毫秒级 idle gap。

### Stage-15 实现合同

新增 `fastspi` / `fastprof`，它们是在 Stage-14 pipeline + Stage-13 Ultra 上再开启：

1. `HAL_SPI_TxCpltCallback()` 只在 Stage-15 flag 打开时直接推进 `lcd_advance_phase_after_completion()`；
2. 非最终 phase 在 callback 内立即 `lcd_start_current_phase()`；该函数只启动下一笔 non-blocking DMA；
3. 最终 pixel chunk 完成时，只做 bounded ownership release；若另一 wire framebuffer 已 queued，则立即开始
   下一帧 CASET phase；
4. ISR 中禁止 framebuffer copy、DMA2D、cache maintenance、malloc、HAL SPI/DMA re-init；
5. 任一 phase start/state error 只 latch ERROR，由主循环 `LCD_Service()` 继续走既有统一 abort/retry；
6. CubeMX SPI5 仍保持 8-bit、DMA byte alignment、80 Mbit/s，不改 `.ioc`。**这是 Stage-15 当时的历史合同；
   Stage-17 已在不改变 DSIZE/80M 的前提下显式升级 `.ioc` 的 DMA feed width/FIFO/burst，见后文 Stage-17，
   不得把本条历史描述误当成当前最终配置。**

H7 HAL 的依据是：normal DMA TX 完成先启用 SPI EOT IRQ；EOT handler close transfer、将 `hspi->State`
恢复 READY，之后才调用用户 `HAL_SPI_TxCpltCallback()`。因此 callback 续接下一次
`HAL_SPI_Transmit_DMA()` 不会重入一个仍 BUSY 的 HAL transaction。

### Stage-15 benchmark

- `lvgl bench opt pipe 30`：Stage-14 baseline；
- `lvgl bench opt fastspi 30`：Stage-15 clean A/B；
- `lvgl bench opt fastprof 30`：Stage-15 + residual profiler。

新增硬证据：

`SPI-FAST phaseChain/frame/queued/err=... frame avg/max=...us`

PASS 要求 `phaseChain>0`, `frame>0`, `queued>0`, `err=0`。如果 fast path 真正把 SPI5 跑满，
`frame avg` 应明显靠近 15.36 ms 的 80 Mbit/s 像素理论值（另加极小 command/EOT/HAL 开销），而不再接近
Stage-14 的约 25.5 ms presented interval。

---

## Stage-16：SPI45 clock truth 诊断与真机结论（2026-08-29，历史阶段）

Stage-15 `fastspi` 把 cooperative phase gap 显著压缩后，曾出现：

```text
47.9 FPS
SPI-FAST frame avg ~= 20.57 ms
```

由于 `153600 B * 8 / 20.57 ms ~= 59.7 Mbit/s`，Stage-16 曾把“运行时 SPI45 可能仍来自
PCLK2=120 MHz，导致 SPI5=/2=60 MHz”作为待验证假设。为证伪/证实该假设，阶段性增加了实际
SPI45 kernel / baud 与 HAL SPI ErrorCode 遥测。

项目所有者随后完成同板真机闭环：

```text
lvgl bench opt fastspi 30
frames=1440 / 30s
fps avg/min/max=48.0/44.0/50.0
PASS=1
handler avg=4447us
bridge avg/max=1963/1969us
DIRECT-RGB565 cpu avg/max=2468/2723us waitAvg=2277us
SPI-FAST frame avg/max/ideal=20578/27287/15360us
kernel/baud=160000000/80000000Hz
HALerr/last=0/0x00000000
```

因此 Stage-16 最终锁定的长期事实是：

1. **60 MHz 假设已排除。** SPI45 实际就是 160 MHz，SPI5 实际就是 80 Mbit/s；20.58 ms 反推的
   59.7 Mbit/s 只是有效 payload 吞吐，不是 kernel/MBR 配置值。
2. Stage-15 EOT chaining 正常，fast private error 与 HAL SPI error 均为 0；剩余约 5.2 ms/frame
   不能再归因于 phase cooperative gap 或 RCC。
3. Stage-16 曾用于诊断的 LCD BSP runtime RCC self-repair **已经废止且不得恢复**。本文第 15 节要求
   CubeMX 能管理的固定时钟只能由权威 `.ioc` 表达；BSP 从 Stage-17 起只读 clock/error 真值。若以后
   发现 160/80 漂移，应修复 `.ioc -> CubeMX Generate -> Keil Rebuild All` 链，而不是运行时偷偷改 RCC。
4. Stage-16 真机还显示，在 SPI 连续占线后 Direct compositor / wire bridge 等 DMA2D wait 比 Stage-14
   更高，支持继续检查 DMA1 从 FMC SDRAM 喂 SPI TxFIFO 的总线粒度与 starvation，而不是重做已经证伪的
   cache pre-clean、256px threshold、shadow/round/text 等方向。

---

## Stage-17：SPI5 32-bit TXDR packing + DMA FIFO/INC4 feed（2026-08-29，已完成真机验证）

### 17.1 优化假设与边界

Stage-16 真机确认 80 Mbit/s 后，旧生成配置的 SPI5 TX feed 仍为：

```text
SPI DSIZE          = 8 bit
SPI FTHLV          = 1 data
DMA FIFO           = disabled / direct mode
DMA memory width   = byte
DMA peripheral     = byte
DMA memory burst   = unavailable in direct mode
```

这会使运行期 framebuffer 以非常细粒度的 DMA/AHB transaction 喂 SPI。Stage-17 **只优化 feed 粒度**：
Stage-13 Ultra、Stage-12 Direct-RGB565、Stage-14 wire pipeline、Stage-15 EOT chaining、146 objects /
363 animations / 2 s churn、FULL DBUF、真实 ST7789 present、WT/WB/NC ownership 全部保持不变。

本阶段不改变 SPI45=160 MHz / SPI5=80 Mbit/s，不增加第三整屏 buffer，不重新优化 LVGL primitive。

### 17.2 权威 `.ioc` 的唯一硬件修改

只在 `STM32H743XIH_fixed.ioc` 修改 SPI5 与 SPI5_TX DMA：

```text
SPI5 DataSize             = 8 bit            // 不变
SPI5 Baud                 = 80 Mbit/s        // 不变
SPI5 FifoThreshold        = 8 data

SPI5_TX DMA FIFO          = ENABLE
DMA FIFO threshold        = FULL
DMA memory alignment      = WORD
DMA peripheral alignment  = WORD             // 对 SPI TXDR 做 32-bit access
DMA memory burst          = INC4
DMA peripheral burst      = SINGLE
```

这里必须特别区分 **DMA1 FIFO unpacking** 与 **H7 SPI TXDR packing**：当前关键机制是后者。
RM0433 对 H7 SPI 明确规定，DMA 管理传输时 packing 根据 TX DMA 的 PSIZE/TXDR access width 自动启用；
DSIZE<=8 bit 且 PSIZE=32 bit 时，一次 32-bit TXDR write 自动形成 4 个 8-bit SPI frame。`FTHLV=8`
对应两个 32-bit TXDR write，同时 packet 不超过 16-frame TxFIFO 的一半。

H7 HAL `HAL_SPI_Transmit_DMA()` 在 DSIZE<=8 且 `MemDataAlignment=WORD` 时会把 DMA transfer count 从
SPI frame 数折算成 `ceil(Size/4)`，而 SPI `TSIZE` 仍使用原始 `Size`。RM0433 还明确规定：DMA packing
下即使待发送 frame 数不是 16/32-bit DMA data size 的整数倍，也会依据 `TSIZE` 自动完成尾部不完整 packet。
因此 Stage-17 把 **MSIZE 和 PSIZE 都设为 WORD**：每个 DMA item 从 SDRAM 读取一个 word，并以一个
32-bit access 写 TXDR；SPI 再按 TSIZE/DSIZE 串行化成原来的 8-bit ST7789 字节流。

DMA1 自身同时开启 FIFO + memory INC4，使一次 AHB memory burst 可以预取 4 个 word，减少与 DMA2D/FMC
争用时的细粒度 arbitration。PBURST 保持 SINGLE，SPI 自己按 TXP/FTHLV request 节奏消费 TXDR write。

### 17.3 尾包、地址和 C 语言安全合同

运行期像素 path 保持：

```text
LCD_DMA_MAX_BYTES = 65504
```

65504 是 32-byte 与 16-byte 的整数倍；240x320 / 240x240 的整帧 RGB565 字节数也都是 16-byte 整数倍，
所以所有 pixel chunk 的首地址与长度都满足当前 WORD×INC4 memory burst，不需要运行时补字节。

ST7789 phase 中：

- CASET data = 4 bytes；
- RASET data = 4 bytes；
- pixel chunks = 16-byte multiple（当前 WORD×INC4 memory burst）；
- CASET/RASET/RAMWR command = 1 byte。

`HAL_SPI_Transmit_DMA(Size=1)` 在 Stage-17 word-aligned DMA 下仍会做一次 32-bit source read，再由 SPI
`TSIZE=1` 只发送一个 8-bit frame。与此同时 `MSIZE=WORD + MBURST=INC4` 的完整 memory burst block 是
16 bytes，因此所有运行期 phase source 同时满足 **word access 与 burst-address alignment**：

- command backing 使用 16-byte NC block，base 由 section 保证 32-byte aligned；
- CASET / RASET data 放在同一 32-byte NC window backing 的 `+0 / +16`，两个起点都 16-byte aligned；
- LCD 双 framebuffer 原本 32-byte aligned，三个 pixel chunk 的 offset 也都是 32-byte multiple。

`lcd_start_bytes()` 不只按 `ceil(count/MSIZE)*MSIZE` 验证 DMA 真实 source footprint，还按
`MSIZE * MBURST` 验证 source address alignment。公开的 `LCD_TryPresentWireRGB565Frame()` 也会在 claim ownership
之前执行同一动态对齐门禁；Camera/SDRAM section 当前 32-byte aligned，满足 Stage-17 的 16-byte 要求。
这样不会把“逻辑只发 1/4 bytes”误当成 DMA 总线访问合同。

另一个容易被忽略的影响是：`SPI5.FTHLV=8` 也会改变上电阶段 blocking `HAL_SPI_Transmit()` 的内部访问。
H7 HAL 在 DSIZE=8、剩余 >=4 frame 且 FTHLV>3 时会从用户 buffer 做 32-bit load 后写 TXDR；工程又固定
`-mno-unaligned-access`。因此 `lcd_init_write()` 只在**启动初始化低频路径**使用一个 16-byte、自然
4-byte aligned 的栈 staging，复制 ST7789 小寄存器 payload 后再调用 HAL。它不进入每帧热路径，也不
新增长期 SRAM 容量型对象。

### 17.4 ownership / ISR / memory 合同完全不变

- SPI5 TX DMA 唯一运行期 owner 仍是 LCD BSP；App/LVGL/Benchmark 不直接启动 SPI DMA。
- Stage-15 EOT callback 仍只允许有界 phase bookkeeping、DWT 统计和下一笔 non-blocking
  `HAL_SPI_Transmit_DMA()`；不在 ISR 做 DMA2D/cache/malloc/阻塞/`HAL_SPI_Init`/`HAL_DMA_Init`。
- DMA2D 与 SPI5 仍按现有 pipeline ownership 并行/互斥规则工作。
- 低 8 MiB WT、中 20 MiB WB、高 4 MiB NC SDRAM 与 scatter/MPU 不改。
- 只把 command/window NC backing 扩为两个很小的 burst-safe block；没有新增第三 framebuffer、AXI/DTCM/D2/SRAM4 大对象。
- 不新增 `.c/.h`、不复制 Pack/HAL 源码、不新增脚本/第二工程/第二 Markdown。
- FTHLV/DMA width/FIFO/burst 的**配置源**只存在于权威 `.ioc`；BSP/benchmark 只读运行时 handle/register 做诊断与 PASS 真实性门禁，不写回、不初始化这些固定硬件参数，因此不构成第二套配置源。

### 17.5 Stage-17 新的硬证据

`LCD_GetSpiBusStats()`、启动日志和 `status` 只读打印：

```text
kernel/baud
SPI FTHLV
DMA memory/TXDR access width
SPI packing frames per TXDR DMA access
DMA FIFO enabled / FIFO threshold raw value
memory/peripheral burst length
HAL SPI error count / last ErrorCode
TX DMA error count / last ErrorCode
```

期望 Stage-17 Generate 后至少看到等价于：

```text
kernel/baud=160000000/80000000Hz
FTH=8
DMA=4->4B
pack=4x
fifo=1
MB/PB=4/1
HALerr=0
DMAerr=0
```

Stage-15 的 `SPI-FAST` 计时再增加 phase 分解：

```text
frame avg/max/ideal=.../.../15360us
phase cmd/pixel/gap=.../.../...us pixelEff=...kbit/s counts=.../...
```

其中 `cmd` 是 CASET command/data + RASET command/data + RAMWR command 的总阶段周期；`pixel` 是当前面板
整帧的所有 pixel DMA chunk 总阶段周期。计时使用**每帧私有 staging**：只有该帧最终 EOT 完成后才把
command/pixel 周期与 phase count 提交到 benchmark totals；开窗前已在 flight 的前导半帧和结束时尚未完成的
尾帧都不会混入分解。这样 `frame ~= cmd + pixel + gap` 始终来自同一批完整帧，可区分“控制/EOT 固定开销”、
“真正 pixel feed starvation”和 callback/start 的 chain gap。

`fastspi` PASS 在 Stage-15 原门禁上增加：

```text
actual kernel/baud = 160000000 / 80000000 Hz
SPI FTHLV = 8 data
DMA FIFO threshold = FULL
DMA memory access = 4 bytes
DMA TXDR access   = 4 bytes
packing factor    = 4
DMA FIFO enabled
memory burst = INC4 / 4 beats
peripheral burst = SINGLE / 1 beat
benchmark-window HAL SPI errors = 0
benchmark-window TX DMA errors = 0
```

这些是“新生成配置确实进入真机”的真实性门禁，不设置武断 FPS 及格线。

### 17.6 真机 A/B 与下一步判据

Stage-16 固定真机基线：

```text
48.0 FPS
handler avg       = 4447 us
bridge avg        = 1963 us
Direct cpu/wait   = 2468 / 2277 us
SPI frame avg     = 20578 us
SPI ideal pixels  = 15360 us
```

恢复/验证仍遵守唯一工程生命周期：

1. 用本包 `.ioc` CubeMX **Generate Code**；
2. 恢复包内权威 `.uvprojx/.uvoptx`；
3. Keil ArmClang V6.24 **Rebuild All**；
4. 检查 `.map`，确认 WT/WB/NC 和片内 SRAM 没有异常漂移；
5. 真机依次运行：

```text
status
lcd test
lcd fps 30
lvgl
lvgl bench opt fastspi 30
status
camera
cam test
```

下一轮优先判断：

- 若 `pixel/frame avg` 明显从 ~20.58 ms 向 15.36 ms 靠近，且 error=0，则 Stage-17 feed 假设成立；
  同时观察 Direct/bridge wait 是否回落，以验证 FMC/AXI transaction 粒度也得到改善。
- 若 feed truth 已确认 `FTH=8 / DMA=4->4 / pack=4 / fifo=1 / MB=4`，但 pixel 仍接近 20 ms，**停止继续盲扫
  FIFO/burst 参数**；下一阶段转向 SPI TXP/request 级硬件计数/示波器 SCK gap、DMA/FMC arbitration，或设计只对
  pixel phase 的更低层 streaming path。
- 若出现 HAL/DMA/LCD error、初始化异常或颜色/GRAM 事务错误，先解码错误和验证 packing 尾包，禁止用高 FPS
  掩盖正确性回归。
- 只有 `lcd test`、LVGL Stress、Camera 共享显示链和 heap/integrity 全部通过后，Stage-17 才能升级为闭环结果。


### 17.7 Stage-17 真机最终结果（2026-08-29）

项目所有者已完成 CubeMX Generate、Keil Rebuild、LCD/LVGL 真机闭环。Stage-17 的 packed feed 配置在运行时
真实读回为：

```text
SPI45 kernel/baud = 160000000 / 80000000 Hz
SPI FTH           = 8 data
DMA               = 4 -> 4 B
SPI packing       = 4x
DMA FIFO          = enabled / FULL
MBURST/PBURST     = INC4 / SINGLE
HAL SPI error     = 0
TX DMA error      = 0
```

LCD 独立链路：

```text
lcd test:
  PASS, transport/ownership errors=0
  animation FPS = 62.3

lcd fps 30:
  frames=1868 / 30001 ms
  avg/min/max=62.3/62.0/62.4 FPS
  errors=0
```

同固件真实 Stress Mixer：

```text
lvgl bench opt fastspi 30
  frames=1833 / 30060 ms
  FPS avg/min/max = 60.9 / 55.7 / 64.0
  PASS=1
  handler avg/max = 4784 / 17157 us
  bridge avg/max  = 1867 / 1876 us
  Direct cpu/wait = 2101 / 1907 us
  WIRE-PIPE accept busy/idle = 1818 / 15
  queuedStart/full/defer/drop = 1818 / 0 / 0 / 0
  SPI frame avg/max/ideal = 15955 / 15966 / 15360 us
  phase cmd/pixel/gap = 15 / 15933 / 7 us
  pixel effective = 77122 kbit/s
  HAL/DMA/LCD errors = 0
  rebuilds=15
  churn avg/max=55634/55942 us
  stress-min=146/363
  integrityFail=0
```

因此 Stage-17 正式锁定以下长期结论：

1. packed feed 假设成立。Stage-15/16 的 `20.58 ms` SPI frame 已降到 `15.955 ms`，只比 80 Mbit/s
   纯 153600-byte pixel 理论值 `15.360 ms` 多约 `0.595 ms`；pixel payload 有效吞吐达到约 `77.1 Mbit/s`。
2. LCD BSP 独立链已稳定达到约 `62.3 FPS`。在当前 240x320 full-frame / 80 Mbit/s 合同下，后续不再把
   SPI FIFO/DMA burst 当第一瓶颈，也不为了最后几个百分点继续盲扫 feed 参数。
3. Stress Mixer 从 Stage-16 的约 `48.0 FPS` 提升到 `60.9 FPS`；Stage-17 后 display transport 已接近物理上限。
4. `WIRE-PIPE accept idle=15` 与同窗口 `rebuilds=15` 一一对应，而普通 queued handoff / deferred / drop 都正常。
   同时每 2 秒 full-tree churn 仍同步阻塞约 `55.6 ms`。这把新的第一残余明确指向**周期性对象树/animation 生命周期
   重建造成 producer starvation**，而不是 steady SPI、DMA2D primitive 或 animation steady tick。
5. Stage-17 后 Direct compositor wait 从上一轮约 `2.28 ms` 回落到约 `1.91 ms`，bridge 也从约 `1.96 ms`
   回落到约 `1.87 ms`，与 DMA1 粗粒度 feed 减少 FMC/AXI 细粒度争用的方向一致；这只是旁证，不单独作为 PASS 条件。
6. 当前 `16 ms` animation/display cadence 的 62.5 Hz 软件节拍已经与 LCD 62.3 FPS 极限非常接近。Stage-18
   **先处理 2 s churn，不先把 timer 改成 15 ms**；只有 churn starvation 消失后仍存在可重复 steady 差额，才做 cadence A/B。

---

## Stage-18：FULL-tree churn animation-list / invalidation fast path（2026-08-29，已完成真机验证）

### 18.1 为什么 Stage-18 直接针对 churn

Stage-17 真机已经给出非常强的因果线索：

```text
rebuilds                    = 15
WIRE-PIPE accept idle       = 15
churn avg                   = 55.634 ms
SPI full-frame transaction  = 15.955 ms
LCD standalone              = 62.3 FPS
LVGL Stress                 = 60.9 FPS
```

benchmark 合同要求每 2 秒完整销毁/重建一次 Stress Mixer，这个压力不能删除。但 LVGL 9.5.0 的通用生命周期路径
包含本场景已经可以证明冗余的链表/invalid-area 管理：

- `lv_obj_destructor()` 对每个对象调用 `lv_anim_delete(obj, NULL)`；如果动画链仍有数百项，146 个对象依次析构会
  重复扫描全局 animation list；
- `lv_anim_start()` 在 `early_apply=true` 且存在 exec callback 时，开始前调用 `remove_concurrent_anims()`，后者
  线性扫描 animation list；从空树重新创建 363 条动画时形成逐渐增长的重复扫描；
- FULL render 下，整个对象树最终一定整屏刷新，重建过程中每个 style/position/object create/delete 产生的大量
  invalid-area bookkeeping 不改变最终 full-frame 结果。

Stage-18 的目标不是减少 churn，而是让**同样的 146 object / 363 real lv_anim_t 全量生命周期 churn**避免这些重复管理成本，
争取把同步阻塞压到现有 active+queued wire buffers 可以覆盖的范围，使 `WIRE-PIPE accept idle` 接近 0。

### 18.2 新 clean A/B 命令

新增：

```text
lvgl bench opt churnfast 30
```

它完整继承 Stage-17：

```text
Stage-4/10 sprite atlases
Stage-9 FULL animation invalidation batching
Stage-12 Direct-RGB565
Stage-13 Ultra animation worker
16 ms anim/refr cadence + timer deadline gating
Stage-14 one-deep wire pipeline
Stage-15 HAL EOT SPI chain
Stage-17 packed DMA feed
146 objects / 363 real lv_anim_t
2 s full-tree destroy/recreate churn
FULL DBUF / real ST7789 present
```

唯一新增策略只在**周期性 `LVGL_Demo_RebuildStress()`** 期间开启；benchmark 初始建树、普通 Demo、历史 `fastspi`
基线全部保持原样，因此必须直接比较：

```text
lvgl bench opt fastspi 30     // Stage-17 固定基线
lvgl bench opt churnfast 30   // Stage-18 clean A/B
```

### 18.3 bulk animation delete：把“每对象扫链”收敛成一次全链释放

Stage-18 只有同时满足以下运行时合同才允许在 `lv_obj_clean(root)` 前调用公开 API `lv_anim_delete_all()`：

```text
benchmark mode == Stress Mixer
current scene == Stress Mixer
next scene == Stress Mixer
Demo animation_count == 363
lv_anim_count_running() == 363
Stage-13 Ultra 上一次完整 363-list contract validation 仍有效
LVGL anim_list_changed == false
```

最后两项通过 `LVGL_Port_IsUltraAnimationContractValid()` 只读查询，不修改 animation engine。

合同成立时：

```text
363 animations: lv_anim_delete_all() once
        -> 仍逐条执行 LVGL allocator/free 生命周期
        -> 当前 Stress deleted_cb/ext-data contract 均为空
146 object subtree: lv_obj_clean(root)
        -> 每个 object destructor 仍完整执行
        -> 其 lv_anim_delete(obj,NULL) 此时面对空 list，变成 O(1) no-op
```

这不是跳过 animation 删除，也不是跳过对象析构；只是把同一批 363 descriptor 的全局删除从 146 次重复查找前置为一次。
任何门禁不成立都不做 global delete，增加 `fallback`，让该 benchmark `PASS=0`。

### 18.4 scanless animation start：仍由 `lv_anim_start()` 分配/插链，只删除已证明不需要的 conflict scan

bulk delete 成功后，当前 Stress 树的 animation list 明确为空，并且 benchmark 的每个新 object 在相同
`var + exec_cb` 组合上不会创建第二条并发 animation。因此 Stage-18 创建每一条新 Stress animation 时：

1. 仍使用标准 `lv_anim_init()` / setter 建立 stack template；
2. 临时把 template `early_apply=false`，调用**公开 `lv_anim_start()`**；因此 LVGL 自己继续负责 descriptor allocation、
   linked-list insertion、`run_round`、`last_timer_run`、timer resume 和 `anim_list_changed`；
3. 成功返回真实 running descriptor 后，恢复 `early_apply=true`；
4. 用公开 `lv_anim_resolve_speed()` 对 duration / reverse_duration / reverse_delay / repeat_delay 做与 stock
   private `resolve_time()` 相同的四项解析；
5. 调用该真实 descriptor 原有的 `path_cb`，然后调用原 `exec_cb` 完成 stock early-apply 初值；
6. Stage-13 Ultra 下一 tick 看到 `anim_list_changed` 后仍重新验证全部 363 条合同，并把无 callback 的
   `start_cb_called` 收敛到其既有 fast-restart 语义。

只有当前单条 animation 满足既有 Ultra/Stress 子集才走这条路径：

```text
var/exec/path non-NULL
custom/start/completed/deleted/get_value callbacks == NULL
repeat == INFINITE
duration/reverse_duration > 0
repeat/reverse delay == 0
not paused
early_apply == true
```

只要 bulk delete 没成功，**整次 rebuild 都禁止 scanless start**；单条合同异常也会对该 animation 回退 stock
`lv_anim_start()` 并增加 fallback。因此 Stage-18 没有复制 Pack `lv_anim.c`，也没有替换 allocator/list owner；它只在
已证明没有 conflict 的 fixed Stress rebuild 中跳过 public start 前面的 O(N) conflict search。

### 18.5 FULL rebuild invalidation batching

在同一个 fast churn rebuild 中，若 display 存在、render mode 为 `LV_DISPLAY_RENDER_MODE_FULL`，并且 invalidation
原本 enabled，则：

```text
lv_display_enable_invalidation(display, false)
    -> bulk animation delete
    -> lv_obj_clean(root)
    -> recreate all 146 objects
    -> recreate all 363 real animations + exact early-apply values
lv_display_enable_invalidation(display, true)
lv_obj_invalidate(root) once
```

FULL 语义下最终仍只需要一张完整新帧。若未来改 PARTIAL/DIRECT、display 不存在或 invalidation 已被其它 owner 关闭，
Stage-18 不接管该状态，增加 fallback 并使 PASS=0；不能把此策略泛化到其它 render mode。

### 18.6 Stage-18 硬证据和 PASS

新增日志：

```text
[LVGLBENCH] CHURN-FAST rebuild/bulkDelete/scanlessStart/invBatch/fallback=...
             semantics=2s-full-tree-146obj/363anim early-apply-preserved
```

30 秒正常窗口通常约 15 次 rebuild；PASS 不依赖“必须正好 15”，而按实时计数关系强制：

```text
fast rebuild          > 0
fast rebuild          == benchmark stress_rebuilds
bulkDelete            == fast rebuild
invBatch              == fast rebuild
scanlessStart         == fast rebuild * 363
fallback              == 0
```

同时 Stage-17 所有门禁继续存在：

```text
146 / 363 integrity intact
Ultra fallback == 0
Direct err == 0
wire drop == 0
SPI-FAST phase/frame/handoff/err valid
actual 160/80 MHz
packed feed truth valid
HAL SPI / TX DMA / LCD / flush errors == 0
heap no sustained leak
```

`status` 另保留最后一次 benchmark 的：

```text
[STATUS] LVGL Stage18 churnFast rebuild/bulk/start/inv/fallback=... mode=... pass=...
```

### 18.7 真机顺序与下一步判据

推荐同固件连续运行：

```text
status
lvgl bench opt fastspi 30
lvgl bench opt churnfast 30
status
```

首要比较不是预设某个漂亮 FPS，而是：

1. `churn avg/max` 是否从 Stage-17 的约 `55.6 ms` 大幅下降；
2. `CHURN-FAST` 是否全部命中且 fallback=0；
3. `WIRE-PIPE accept idle` 是否从恰好与 rebuild 同量的 `15` 显著下降，理想情况接近 0；
4. FPS 是否从 `60.9` 更接近同板 `lcd fps` 的约 `62.3`；
5. steady `SPI frame ~=15.95 ms`、packed feed truth 和全部 error/integrity 门禁必须保持不变。

如果 churn 已降到 pipeline 能覆盖的区间、`accept idle` 接近 0、FPS 也接近 62.3，则 Stage-18 闭环，**停止继续微调
SPI/DMA2D**；此时显示带宽本身已基本成为上限。

如果 `CHURN-FAST` 全命中但 churn 仍明显高于约 30 ms，下一阶段优先对 churn 内部做低扰动 DWT 分解，例如
object child-array realloc/free、style create/remove、LVGL allocator/TLSF，而不是再猜 steady renderer。

只有在 churn starvation 已基本消失、错误为 0，但可重复 steady FPS 仍明显低于 62.3 时，才允许新增 15 ms producer
cadence A/B；历史 `16 ms` mode 继续保留，不能直接把产品/benchmark 默认永久改成 15 ms。

### 17.7 Stage-17 真机最终结果（2026-08-29）

项目所有者已完成 CubeMX Generate / Keil Rebuild / 实板功能与性能闭环。运行时配置真值：

```text
SPI45 kernel / SPI5 baud = 160000000 / 80000000 Hz
SPI FTHLV                 = 8 data
DMA memory/periph width   = 4 -> 4 B
SPI packing               = 4x
DMA FIFO                  = enabled, FULL threshold
DMA memory/periph burst   = INC4 / SINGLE
HAL SPI errors            = 0
DMA TX errors             = 0
```

独立 LCD transport：

```text
lcd test:
  animation FPS = 62.3
  stress=64
  errors=0
  PASS

lcd fps 30:
  frames=1868 / 30001 ms
  avg/min/max = 62.3 / 62.0 / 62.4 FPS
  errors=0
  PASS
```

Stage-17 `lvgl bench opt fastspi 30`：

```text
frames=1833 / 30060 ms
FPS avg/min/max = 60.9 / 55.7 / 64.0
PASS=1
handler avg/max = 4784 / 17157 us
bridge avg/max  = 1867 / 1876 us
Direct RGB565 cpu/wait = 2101 / 1907 us
WIRE-PIPE accept busy/idle = 1818 / 15
queuedStart=1818 queueFull=0 deferred=0 drop=0

SPI-FAST:
  frame avg/max/ideal = 15955 / 15966 / 15360 us
  command / pixel / gap = 15 / 15933 / 7 us
  pixel effective rate = 77122 kbit/s
  HALerr=0 DMAerr=0
```

与 Stage-16 同板基线相比：

```text
FPS              48.0 -> 60.9      (+26.9%)
SPI frame avg    20.578 -> 15.955 ms (-22.5%)
effective pixel  ~59.7 -> 77.1 Mbit/s
Direct wait      2.277 -> 1.907 ms
bridge avg       1.963 -> 1.867 ms
```

因此 Stage-17 结论锁死：**80 MHz 配置本身一直正确，旧 20.58 ms 的主要损失来自 SPI5 TX DMA/TXDR
feed 粒度，而不是 RCC、EOT cooperative gap 或 LVGL renderer。32-bit TXDR packing + DMA FIFO/INC4 已把
整帧 SPI transaction 推到距 15.36 ms 像素理想值约 0.60 ms，独立 LCD 路径达到稳定 62.3 FPS。**

后续禁止重新把 RCC=60 MHz、DMA byte feed、cache pre-clean、256px task threshold 当作当前第一瓶颈。
Stage-17 packed feed 从此属于已验证显示 transport 基线。

---

## Stage-18：2 s Stress full-tree churn lifecycle fast path（2026-08-29，已完成真机验证）

### 18.1 Stage-17 后的新瓶颈证据

Stage-17 后独立 LCD 已稳定 `62.3 FPS`，而完整 Stress benchmark 为 `60.9 FPS`。steady transport 已基本
碰到 `16 ms` LVGL cadence / `15.955 ms` SPI frame 的共同上限，因此不应先把 timer period 从 16 ms
盲改成 15 ms。

最新日志同时出现一个非常强的对应关系：

```text
WIRE-PIPE accept busy/idle = 1818 / 15
stress rebuilds            = 15
churn avg/max              = 55634 / 55942 us
```

30 s benchmark 每 2 s 强制销毁/重建一次完整 Stress tree，恰好 15 次；15 次 producer `idle` 又恰好与
15 次 rebuild 对齐。约 55.6 ms 的 cooperative 主线程阻塞足以在 active/queued wire frame 被消费后造成
短暂 producer starvation。因此 Stage-18 只优化**真实的对象/animation lifecycle churn**，不改变 steady
renderer、SPI、DMA2D、timer cadence 或 benchmark 压力规模。

### 18.2 LVGL 9.5 churn 中已确认的 O(N²) 管理成本

LVGL 9.5.0 `lv_anim_start()` 在 `early_apply=true` 时先调用 `remove_concurrent_anims()`，后者线性扫描当前
animation list，检查相同 `var + exec_cb`；Stress 新建 363 条动画时形成重复 O(N) start scan。

另一方面，普通 Widget 析构会按对象清理其 animation。当前全树 churn 有 146 个对象 / 363 animations；
若逐对象删除，每次 `lv_anim_delete(var,NULL)` 也需要扫描 animation list。Stage-18 在确认**运行中的全局
animation list 恰好就是当前 363 条已通过 Ultra contract 的 Stress animations**后，先使用公开
`lv_anim_delete_all()` 一次性清空，因此后续对象析构仍走 LVGL stock 生命周期，但每个对象看到的 animation
list 已为空。

本阶段不复制/patch `lv_anim.c`，不关闭 LTO，不新增 Pack source。

### 18.3 `churnfast` 实验模式

新增：

```text
lvgl bench opt churnfast 30
```

它继承 Stage-17 全部已验证产品/benchmark 路径：

```text
Stage-4/10 immutable WB-SDRAM sprite atlases
Stage-9 FULL animation invalidation batching
Stage-12 Direct-RGB565 compositor
Stage-13 Ultra 363-real-lv_anim worker
16 ms anim/refr timers + deadline gating
Stage-14 one-deep wire pipeline
Stage-15 EOT chaining
Stage-17 packed SPI feed
146 objects / 363 animations
2 s full-tree destroy/rebuild
FULL DBUF + real ST7789 presented FPS
```

唯一新增策略只在 2 s rebuild 临界区启用。

### 18.4 bulk animation delete 的硬门禁

只有以下条件全部成立时才允许调用全局 `lv_anim_delete_all()`：

```text
benchmark mode == true
old scene == Stress Mixer
new scene == Stress Mixer
Demo tracked animation_count == 363
lv_anim_count_running() == 363
Stage-13 Ultra last full-list contract validation is still valid
LVGL anim_list_changed == false since that validation
```

调用公开 `lv_anim_delete_all()` 后还必须立即读回 `lv_anim_count_running()==0`；只有这一后置条件也成立，
才允许新树进入 scanless start。若未来 LVGL lifecycle 行为变化导致 bulk clear 后仍残留 animation，立即 fallback，
不得继续假定全局 list 已清空。

Ultra contract已经要求每条 animation：

```text
var != NULL
exec_cb != NULL
custom/start/completed/deleted/get_value callbacks == NULL
repeat == infinite
duration/reverse_duration > 0
repeat/reverse delay == 0
not paused
early_apply == true
path_cb != NULL
```

所以该 gate 同时证明当前 list 没有其它页面/owner 的额外 animation。任何条件不满足立即回退 stock per-object
lifecycle，并增加 `fallback`；benchmark 必须 `PASS=0`，禁止为了 FPS 批量删除不属于 Stress 的 animation。

### 18.5 scanless start 仍创建真实 `lv_anim_t`

Stage-18 不直接操作 LVGL linked-list allocator，也不伪造 animation descriptor。每条新 animation 仍由公开：

```text
lv_anim_start()
```

分配并插入真实 LVGL animation list。

对这个刚刚 `delete_all` 后重新建立、且源码保证每个新对象对同一个 exec callback 至多一条 animation 的固定
Stress 合同，唯一需要绕开的只是 `lv_anim_start()` 开头的 redundant conflict scan：

```text
template early_apply=true
    -> 临时 early_apply=false
    -> lv_anim_start(template)      // 真实 allocator/list ownership，跳过 remove_concurrent_anims
    -> template 恢复 early_apply=true
    -> returned real lv_anim_t:
         resolve duration/reverse_duration/reverse_delay/repeat_delay
         early_apply=1
         current_value = original path_cb(real_anim)
         original exec_cb(var,current_value)
```

这里手工补回的顺序严格对应 LVGL 9.5 `lv_anim_start()` 的 early-apply 分支；`get_value/custom/start/lifecycle`
callback 在 Stress contract 中均为 NULL。duration resolver 使用公开 `lv_anim_resolve_speed()`，所以未来即使
Stress 把 literal duration 改成 `lv_anim_speed()` 也不会静默改变 start 语义。

363 条 descriptor、原 `var/path_cb/exec_cb/duration/delay/reverse/repeat`、时间语义与下一 tick 的 Stage-13
Ultra worker全部保持。若任意 template 不满足固定 contract，该 animation 立即回退 stock start 并增加
`fallback`，从而使本轮 benchmark 失败而不是静默混用。

### 18.6 FULL rebuild invalidation batching

对象树销毁 + 重建期间，FULL render 最终只需要一张完整新帧。若 display 为 FULL 且 invalidation 原本 enabled：

```text
lv_display_enable_invalidation(display,false)
    -> lv_obj_clean(root)
    -> rebuild 146 objects + 363 real animations
lv_display_enable_invalidation(display,true)
lv_obj_invalidate(root) once
```

这与 Stage-9 animation tick batching 的原则相同，但作用域仅是 2 s full-tree rebuild。PARTIAL/DIRECT、display
无效、或 invalidation 已被其它 owner 关闭时均 fallback，不能自动沿用。

### 18.7 新的真实性与成本分解

新增：

```text
[LVGLBENCH] CHURN-FAST
rebuild/bulkDelete/scanlessStart/invBatch/fallback=...
phase del/clean/build avg=.../.../...us max=.../.../...us
```

DWT phase 定义：

- `del`：单次 `lv_anim_delete_all()`；
- `clean`：animation list 已清空后的 `lv_obj_clean(root)`；
- `build`：新 Stress objects/styles/363 scanless real-animation start；
- 原有 `churn avg/max`：完整 `LVGL_Demo_RebuildStress()` 端到端时间，继续作为 A/B 主指标。

`churnfast PASS=1` 额外强制：

```text
fast-churn enabled
rebuild > 0
fast rebuild count == benchmark rebuild count
bulkDelete == rebuild
invBatch == rebuild
scanlessStart == rebuild * 363
fallback == 0
objects/anims min == 146 / 363
integrityFail == 0
并继续满足 Stage-17 SPI/DMA/HAL/heap/ownership 全部门禁
```

### 18.8 真机 A/B 与决策规则

先保留 Stage-17 已验证基线，再运行：

```text
status
lvgl bench opt fastspi 30
lvgl bench opt churnfast 30
status
```

首要比较：

```text
fastspi baseline:
  FPS      = 60.9
  churn    = 55.634 ms avg
  idle     = 15

churnfast:
  FPS / churn avg / WIRE idle
  CHURN-FAST phase del/clean/build
```

判断规则：

1. 若 churn 明显下降、`WIRE-PIPE idle` 同步下降并且 FPS 向独立 LCD 的 62.3 FPS 靠近，Stage-18 假设成立；
2. 若 `del` 很小但 `build` 仍是大头，则下一阶段只研究 object/style/allocator bulk construction，不再碰 animation delete；
3. 若 scanless start 真命中但 `build` 几乎不降，说明 363 次 conflict scan 已不是 55 ms 的主因，应立即停止沿此方向扩大 private optimization；
4. 若 churn 已降到接近一帧时间但 FPS 仍约 60.9，则再检查 16 ms timer phase/pacing，而不是先改 15 ms；
5. `fastspi` 历史模式保持 Stage-17 行为不变。Stage-18 在真机 A/B 闭环前只作为 benchmark 实验路径，不升为普通 Demo 产品默认。

---

## Stage-18 真机闭环与 Stage-19：SPI TxFIFO headroom + 15 ms saturation A/B（2026-08-29）

### 19.1 Stage-18 真机最终结论

项目所有者已完成同固件 Stage-17 baseline 与 Stage-18 `churnfast` 30 s A/B：

```text
fastspi 30:
  FPS avg/min/max = 60.9 / 55.4 / 64.0
  handler avg/max = 4753 / 16815 us
  SPI frame avg   = 15955 us
  pixel           = 15933 us, 77122 kbit/s
  WIRE busy/idle  = 1818 / 15
  churn avg/max   = 54343 / 55064 us
  PASS=1

churnfast 30:
  FPS avg/min/max = 62.2 / 60.0 / 64.0
  handler avg/max = 4741 / 17281 us
  SPI frame avg   = 15955 us
  pixel           = 15933 us, 77122 kbit/s
  WIRE busy/idle  = 1853 / 14
  CHURN-FAST rebuild/bulk/start/inv/fallback = 14/14/5082/14/0
  phase del/clean/build avg = 449 / 1376 / 12045 us
  churn avg/max   = 13964 / 14147 us
  stress-min      = 146 / 363
  integrityFail   = 0
  PASS=1
```

因此 Stage-18 正式锁定：

1. full-tree churn 从约 `54.3 ms` 降至约 `14.0 ms`（约 -74%），且 146 objects / 363 real animations / 2 s lifecycle churn 全部保留；
2. `scanlessStart == rebuild * 363`、fallback=0，证明优化真实命中而非删减动画；
3. FPS 从 60.9 升到 62.2，已经贴近 Stage-17 独立 LCD 的 62.3 FPS；
4. steady SPI frame/pixel 完全未变化，HAL/DMA/LCD error=0，说明收益来自 producer churn 而不是改变 transport；
5. churn 已小于当前单帧 SPI transaction `15.955 ms`，因此后续不再把 full-tree lifecycle 当作平均 FPS 第一瓶颈。`build ~=12.0 ms` 仍可作为 latency/jitter 诊断，但没有证据支持继续为平均吞吐扩大 private lifecycle optimization。

### 19.2 Stage-19 为什么只追最后的 transport / pacing margin

Stage-18 后三个上限已经非常接近：

```text
LVGL Stress presented ~= 62.2 FPS
independent LCD       ~= 62.3 FPS
16 ms timer cadence   = 62.5 Hz
SPI frame avg 15.955 ms -> ~=62.68 frame/s transport ceiling
```

所以 Stage-19 不再修改 renderer、animation engine、churn、DMA2D ownership 或 framebuffer 数量，只做两个可分离验证：

A. **SPI TxFIFO headroom**：权威 `.ioc` 把 SPI5 `FTHLV` 从 8 data 改为 4 data；其它 Stage-17 packed feed 参数全部不变。
B. **producer saturation**：新增 `lvgl bench opt sat15 30`，只在 Stage-18 `churnfast` 基础上把 animation/display timer 从 16 ms 临时改为 15 ms。

这样同一 Stage-19 固件可以先用独立 `lcd fps` 判断 FTH4 是否改善 transport，再用 `churnfast` vs `sat15` 判断 16 ms scheduler ceiling 是否仍限制 LVGL；两个结论不会混在一个 benchmark 差值里。

### 19.3 FTHLV 8 -> 4 的硬件依据与边界

H743 SPI TxFIFO 有 16 个 byte 基本元素。RM0433 定义 TXP：当 TxFIFO 至少有 `FTHLV` 个空位置时请求 service/DMA。当前 DSIZE=8、32-bit TXDR access 一次写入 4 个 8-bit frame，因此 FTHLV 必须选择 4 的整数倍；4 和 8 都合法。

Stage-17 的 FTH8 steady 行为是在 FIFO 约剩 8 个 frame 时才触发新的 32-bit feed；FTH4 会在 FIFO 约仍有 12 个 frame 时触发下一 word，更早给 DMA/FMC latency 留余量，同时每次 TXDR access、DMA item 数、SPI bit rate 都不变。它是**同一 4x packing path 的 headroom 调整**，不是把 DMA 改回 byte feed。

权威 `.ioc` 当前 Stage-19 只改：

```text
SPI5.FifoThreshold = SPI_FIFO_THRESHOLD_04DATA
```

保持：

```text
SPI45 kernel = 160 MHz
SPI5 baud    = 80 Mbit/s
DSIZE        = 8 bit
DMA FIFO     = ON / FULL
MSIZE/PSIZE  = WORD / WORD
MBURST       = INC4
PBURST       = SINGLE
```

BSP 不运行时写 FTHLV；Generate/Rebuild 后只读寄存器做真实性门禁。`fastspi/churnfast/sat15` 的 PASS 从 Stage-19 起要求 `FTH=4`，其余 Stage-17 feed truth 与 HAL/DMA error=0 门禁不变。

### 19.4 `sat15` benchmark 合同

新增：

```text
lvgl bench opt sat15 30
```

它与 Stage-18 `churnfast` 唯一软件差异：

```text
churnfast: anim/refr = 16 / 16 ms
sat15:     anim/refr = 15 / 15 ms
```

其它全部相同：146 objects、363 real animations、2 s full-tree churn、CHURN-FAST、Direct-RGB565、Ultra、wire pipeline、SPI EOT chain、packed feed、FULL DBUF、真实 ST7789 presented FPS。animation duration/reverse duration 仍是毫秒时间语义；benchmark 退出/失败/手工 stop 后继续恢复进入 benchmark 前的 timer period。

PASS 对 `sat15` 强制读取 `LVGL_Port_GetHighRateTimerPeriodMs()==15`；所有 Stage-18 churn 与 Stage-17 transport 门禁继续存在。

### 19.5 Stage-19 真机顺序与判据

CubeMX Generate + Keil Rebuild All 后运行：

```text
status
lcd test
lcd fps 30
lvgl
lvgl bench opt churnfast 30
lvgl bench opt sat15 30
status
```

判据：

1. `status` / benchmark 必须读回 `FTH=4 DMA=4->4B pack=4x fifo=1 MB/PB=4/1`，HAL/DMA/LCD errors=0；
2. 先比较 Stage-19 `lcd fps` / `SPI-FAST pixel` 与 Stage-18 的 `62.3 FPS / 15933 us / 77.122 Mbit/s`：若 FTH4 让 pixel 明显下降，则保留；若无收益或退化，下一版恢复 FTH8，不继续盲扫；
3. 在同一 Stage-19 固件比较 `churnfast` vs `sat15`。只有 `sat15` 在 error=0、363 animation 语义完整时稳定提高 presented FPS/min-FPS，15 ms 才有价值；若只增加 handlerCPU 而 FPS 不变，则产品/历史 benchmark 保留 16 ms；
4. 如果独立 LCD 与 `sat15` 都已达到新的 transport ceiling，则停止继续以 FPS 为目标微调 LVGL；后续优化应由真实产品 UI latency/power/CPU headroom 需求驱动。

---

## Stage-19 真机最终闭环与 Stage-20 LVGL Release Candidate RC1（2026-08-29）

> 本节是本文当前最高优先级的 LVGL 发布候选基线。它覆盖 Stage-19 章节中“待验证”的判断分支；
> Stage-1～19 的 benchmark 命令和历史结论继续保留用于回归，但普通产品运行策略以本节为准。

### 20.1 Stage-19 真机结果：FTH4 与 15 ms 都正式通过

项目所有者已在同一 STM32H743XIH6 实板完成 Stage-19 传输链、自检和两组 30 s A/B。关键数据：

```text
lcd test:
  LCDFPS avg/current/min/max = 64.1 / 64.2 / 63.9 / 64.2
  transport/ownership PASS
  stress=64
  errors=0

lvgl bench opt churnfast 30:
  FPS avg/min/max = 62.1 / 58.0 / 64.0
  handler avg/max = 4735 / 15856 us
  handlerCPU      = 58.5%
  bridge avg/max  = 1847 / 1890 us
  Direct RGB565   = 2114 us avg, wait 1912 us
  timer           = 16 / 16 ms
  WIRE busy/idle  = 1850 / 15
  SPI frame       = 15412 us
  SPI pixel       = 15389 us
  pixelEff        = 79849 kbit/s
  FTH             = 4
  HAL/DMA/LCD err = 0
  churn avg/max   = 14022 / 14166 us
  PASS=1

lvgl bench opt sat15 30:
  FPS avg/min/max = 64.7 / 61.7 / 66.0
  handler avg/max = 3864 / 16911 us
  handlerCPU      = 49.7%
  bridge avg/max  = 1878 / 1879 us
  Direct RGB565   = 2114 us avg, wait 1912 us
  timer           = 15 / 15 ms
  WIRE busy/idle  = 1940 / 5
  SPI frame       = 15419 us
  SPI pixel       = 15397 us
  pixelEff        = 79807 kbit/s
  CHURN fast      = 14/14/5082/14/0
  churn avg/max   = 14202 / 14339 us
  stress-min      = 146 / 363
  integrityFail   = 0
  HAL/DMA/LCD err = 0
  PASS=1
```

因此 Stage-19 的长期结论正式锁定：

1. **FTHLV=4 保留。** 相比 Stage-17/18 的 FTH8，完整 SPI transaction 从约 `15.955 ms` 降到约 `15.41 ms`，pixel payload 从约 `77.1 Mbit/s` 提升到约 **79.8 Mbit/s**，已经非常接近 80 Mbit/s 物理线速；独立 LCD 从约 62.3 FPS 提升到约 **64.1 FPS**。
2. **15 ms animation/display cadence 保留为发布默认。** 在同一 FTH4 固件中，Stress Mixer 从 16 ms 的 62.1 FPS 提升到 **64.7 FPS**，同时 handlerCPU 反而从 58.5% 降到 49.7%，说明它主要改善 producer/consumer phase/pacing，而不是靠持续增加无效 CPU 工作换 FPS。
3. `sat15` 仍保持 146 objects / 363 real animations / 2 s full-tree churn / Direct-RGB565 / Ultra / wire pipeline / SPI EOT chain / packed feed / 真实 ST7789 present，且全部 ownership/error/integrity 门禁通过，因此不是“减负跑分”。
4. 当前 transport 已几乎到物理极限：153600-byte full frame 在 80 Mbit/s 下理想 pixel wire time 为 `15360 us`，实测 pixel 约 `15389..15397 us`。**后续禁止再为了几十微秒盲扫 SPI FTH/burst/cache 参数。**
5. Stage-18 churn 已约 `14 ms`，也已低于单帧 SPI transaction。平均 FPS 方向已经基本闭环，后续优化优先级必须转向发布稳定性、正常 Demo/真实 UI 一致性、错误恢复、CPU headroom、latency 和长期 soak，而不是继续制造 benchmark-only 分支。

### 20.2 Stage-20 的目标：把“benchmark 最快路径”收敛成“正常产品路径”

Stage-20 不新增新的时钟、MPU、SDRAM、SPI packing 或 DMA2D 硬件实验。`.ioc` **保持 Stage-19 完全不变**：

```text
CPU/SYSCLK   = 480 MHz
HCLK         = 240 MHz
FMC kernel   = 280 MHz
SDRAM SDCLK  ~= 140 MHz
SPI45 kernel = 160 MHz
SPI5         = 80 Mbit/s / DSIZE=8
SPI FTHLV    = 4 data
DMA TX       = FIFO ON / FULL
MSIZE/PSIZE  = WORD / WORD
MBURST/PBURST= INC4 / SINGLE
```

Stage-20 的工作是把**已由真机 A/B 证明有效**的策略分成“通用产品默认”和“Stress scene 8 专用产品默认”，并保留所有历史 benchmark 入口作为可重复回归工具。

### 20.3 通用 LVGL 产品默认策略

`App_Init()` 在 LCD + LVGL Port + Demo 都成功后统一应用 Release Candidate profile：

```text
LVGL DMA2D policy       = stock (`flags=0`)
FULL animation invalidation batching = ON
timer deadline gating  = ON
animation/refr timer    = 15 ms / 15 ms
wire present pipeline   = ON
SPI EOT fast chaining   = ON
Stage-19 packed feed/FTH4 = CubeMX hardware contract, runtime read-only verify
residual profiler       = OFF
Stage-5B cache-aware / threshold = OFF
Stage-12 fast-restart   = OFF
Ultra generic default   = OFF
```

这里刻意**没有**把所有历史实验都打开：

- Stage-5B cache bypass 已真实跳过约 113 MB/30 s 的 stock-equivalent scan，但没有可测 handler/FPS 收益，因此 release 继续用 LVGL 9.5 stock DMA2D evaluator/cache policy；
- 256px threshold 两轮实板都无收益，因此 release 不启用；
- Stage-11 中间 ARGB8888 full-screen layer 已被 Stage-12 Direct-RGB565 取代，不重新引入；
- Stage-12 fast-restart 只属于历史 MAX A/B，Stress 产品态直接使用后续更快且已验证的 Stage-13 Ultra；其它普通场景继续 stock animation engine。

#### 20.3.1 FULL invalidation batching 的发布级收紧

Stage-9 原 benchmark 假设 Stress 每个 animation tick 都有大量 setter，因此每 tick 最后整屏 invalidate 一次完全成立。
发布版必须同时照顾静态页面：**如果当前 `lv_anim_count_running()==0`，animation timer 直接走 stock 行为，不合成人工 full invalidation。**

只有确实存在 animation 且 display 为 FULL、invalidation 原本 enabled、active screen 合法时，才：

```text
disable invalidation
  -> animation worker / callbacks
  -> optional Stress post-callback snapshot
restore invalidation
  -> invalidate active screen once
```

任一条件不成立都会走完整 stock/Ultra fallback，并仍执行 animation post callback；禁止出现“fallback 后 Direct snapshot 没执行”这种状态失步。

### 20.4 正常 Demo scene 8 正式启用完整 Stress 优化

Stage-19 之前，最快路径主要存在于 `lvgl bench opt ...`，普通 Demo scene 8 只默认使用 32 个 rotation sprite。
Stage-20 要求普通用户进入 Stress Mixer 时看到的就是已验证产品路径，而不是较慢的历史展示路径。

当 **非 benchmark** 且 scene=8 时，Release Demo 自动准备：

```text
32 rotation tiles  -> Stage-4 immutable WB-SDRAM atlas
96 styled tiles    -> Stage-10 immutable WB-SDRAM atlas
128 tile objects   -> 全部仍然存在、仍是 animation target，但 refresh 时 hidden
animation tick end -> snapshot 128 sprite command states
LVGL draw marker   -> Stage-12 Direct-RGB565 compositor
                   -> 128 ARGB8888 sprites directly blend into active RGB565 WT draw buffer
16 labels          -> 继续由真实 LVGL text renderer 绘制
363 real lv_anim_t -> exact contract 成立后启用 Stage-13 Ultra
```

产品 Stress 合同仍是：

```text
146 objects
363 real LVGL animations
128 tile objects/states
16 live labels
FULL double RGB565 draw buffers
native LVGL DMA2D + Direct compositor + wire bridge
15 ms animation/refr cadence
wire pipeline + SPI EOT chain + FTH4 packed feed
real ST7789 present
```

离开 scene 8：

- Direct compositor / root marker callback立即解绑；
- Ultra 关闭；
- 其它 8 个正常场景继续使用 **stock LVGL animation engine**，但保留通用的 invalidation batching、15 ms cadence、deadline gate、wire pipeline 和 SPI fast chain。

#### 20.4.1 产品 fallback 必须可见且可诊断

Release scene 8 不允许“优化半启用”：

- atlas / marker / direct hook 准备失败：不进入 Stress direct 状态，记录 `release fallback`；
- build 后若不是完整 `146/363`：关闭 Ultra 与 Direct，已经隐藏的 sprite 对象全部恢复为独立可见 image objects，至少保持安全可见的 Stage-10 类路径；同时 health 失败，不能把降级状态宣称为 RC healthy；
- release health 在当前 scene 8 时要求 `stress_optimized/direct_ready/tile_cache_ready/Ultra enabled` 全部成立。

### 20.5 Stage-20 runtime health：发布状态不再靠看几十行日志猜

新增统一 RC health mask。启动和 `status` 都打印：

```text
LVGL RC20: configured=... health=0x........ ...
[STATUS] LVGL RC20 configured=... health=... applyFail=...
```

**健康发布态要求 `configured=1` 且 `health=0x00000000`。** mask 位定义：

```text
bit0   Port 未初始化
bit1   Demo 未初始化
bit2   DMA2D policy 不是 stock / hook 未 ready
bit3   FULL animation invalidation batching 未开启
bit4   timer deadline gate 未开启
bit5   timer 不是 release 15 ms
bit6   wire pipeline 未开启
bit7   SPI fast chain 未开启
bit8   SPI/CubeMX feed readback 不等于 Stage-19 FTH4 packed contract
bit9   SPI HAL / DMA / LCD transport error 曾出现
bit10  Demo release profile/fallback/Stress direct contract 不成立
bit11  LVGL render ownership/error：native DMA2D error/busy、flush error、batch/direct error、wire drop 或 Ultra fallback
```

`health` 是**只读诊断**，不会在 BSP 运行时偷偷修 RCC/MPU/SPI feed。bit8 若出现，必须回到权威 `.ioc` / CubeMX Generate / Keil 工程检查配置漂移。

说明：错误计数按当前固件生命周期累计，因此一次真实错误发生后 health 可以继续保持非零；这对发布候选比“自动清掉错误看起来健康”更安全。需要建立新的 clean health 基线时应重新启动并复现。

历史 benchmark 会刻意临时关闭/替换部分产品策略，因此**benchmark 活动窗口内**查询 RC health 可能非零，这是诊断模式的预期结果；发布门禁看的是正常运行或 benchmark 结束并恢复策略后的 `status`。

### 20.6 历史 benchmark 仍然必须可回归

产品默认变快**不能破坏 Stage-1～19 的实验可比性**。Benchmark 启动时继续 snapshot 当前产品策略，按所选历史模式临时覆盖：

- `lvgl bench 30` 仍是 live-transform 历史基线；
- `lvgl bench opt 30` 仍是 Stage-4 sprite + stock DMA2D 历史基线；
- cache/threshold/residual/invbatch/tiles/batch/direct/max/ultra/pipe/fastspi/churnfast/sat15 的语义保持原定义；
- benchmark 退出、失败或手工 stop 后恢复进入 benchmark 前的产品 policy；
- benchmark Demo 模式与 Release Demo flag 分离，不能因普通 scene 8 已经优化就让历史 A/B 偷偷继承产品 Direct/Ultra。

### 20.7 新增唯一发布性能门禁：`release` / `rc`

新增：

```text
lvgl bench opt release 30
# 等价短别名：
lvgl bench opt rc 30
```

该模式不是新的优化算法，而是把当前 Release Candidate 性能栈组合成一个固定验收入口：

```text
stock DMA2D
FULL invalidation batching
128 WB-SDRAM sprites
Direct-RGB565
363 real-animation Ultra
15 ms anim/refr
lv_timer deadline gate
one-deep wire pipeline
SPI EOT chain
FTH4 + 4x packed DMA feed
Stage-18 fast churn
146 objects / 363 animations / 2s full-tree churn
real ST7789 presented path
```

`release PASS=1` 不设置武断的 FPS 数字门槛；它继续依赖硬真实性/正确性条件：Direct blend count、Ultra 363 contract、churn exact counts、SPI feed readback、HAL/DMA/LCD error=0、heap/integrity、wire ownership 等全部成立。

结束时新增：

```text
[LVGLBENCH] RELEASE-RC20 contract ... pass=1 semantics=146obj/363anim/2s-churn real-ST7789
```

Stage-19 的 `sat15 30 = 64.7 FPS` 是当前已验证参考值，但环境、采样 phase 和正常抖动都可能造成小幅变化；**不能把 64.7 写成 PASS 的硬阈值。**

### 20.8 Stage-20 RC2：LVGL 聚焦发布验证顺序

项目所有者已经确认 LCD/Camera/UART/DSP/页面调度等非 LVGL 模块在本项目此前版本中完成过功能回归；
**只要本轮修改没有触碰这些模块的 owner、DMA/cache/MPU/时钟/SDRAM 合同，就不要为了形式重复做整机长测试。**
Stage-20 RC2 的发布验证聚焦 LVGL 本身，目标是用最少命令证明正常产品 scene 8 与 release benchmark 都走同一套已验证优化链。

Stage-20 `.ioc` 与 Stage-19 完全相同；RC2 只修改 LVGL Demo/UART 控制面，不改变 SPI/DMA2D/MPU/scatter/SDRAM。
本地仍应至少做一次 Keil V6.24 **Rebuild All**，确认 0 error 且无新增 relevant warning。

#### A. 手工 scene 选择必须真正锁定

RC1 暴露了一个发布前控制面问题：

```text
lvgl scene 8
[LVGL] scene=8 Stress Mixer
```

虽然命令当时确实完成了 scene 8 rebuild，但 Demo 自己的 6 s auto-scene timer 仍继续运行，因此稍后 `status` 可能已经显示 scene 0/1 等其它场景。
这不是 Direct/Ultra failure，但会让手工 scene 验证失去确定性。

RC2 规定：

```text
lvgl scene N
```

成功后必须同时关闭 Demo 的 6 s 自动轮播并锁定该场景；只有显式：

```text
lvgl scene auto
```

才重新开启 6 s rotation。benchmark 自己仍锁定 Stress Mixer，不受 auto-scene 开关影响。

`status` 的 LVGLDEMO 行新增：

```text
auto=0/1
```

因此最小正常产品路径门禁只需要：

```text
lvgl scene 8
# 等待超过 6 s（例如 8 s），证明不会自动跳场景
status
```

必须仍看到：

```text
LVGLDEMO scene=8/8 Stress Mixer auto=0 objects=146 anims=363
LVGL RC20 configured=1 health=0x00000000
demo release/stress/direct/cache/fallback=1/1/1/1/0
ANIM-ULTRA fallback=0
DIRECT err=0
WIRE drop=0
HALerr=0 DMAerr=0 LCD errors=0
```

这条短测试比重新跑 scene 0..8 或其它已验证模块更有发布价值，因为它直接证明**普通用户场景**而不是 benchmark 专用场景正在走 RC release path。

#### B. LVGL release benchmark：短而固定

Stage-20 RC1 已经完成：

```text
release 30 = PASS / 64.7 FPS
release 35 = PASS / 64.7 FPS
release 60 = PASS / 64.7 FPS
```

关键 SPI/Direct/Ultra/churn/heap 指标高度重合，所以后续版本**禁止再要求 120 s 或重复多轮长 soak 作为常规门禁**。
只要本轮没有修改性能链，通常不需要重复 benchmark；若修改了 `lvgl_demo.c/lvgl_port.c/lvgl_benchmark.c` 的运行语义，最多补一轮：

```text
lvgl bench opt release 15
```

即可做快速回归。PASS 仍要求：

```text
PASS=1
stress-min=146/363
integrityFail=0
CHURN fallback=0
ANIM-ULTRA fallback=0
DIRECT err=0
WIRE drop=0
SPI FAST err=0
HALerr/DMAerr/LCDerr=0
heap 无持续下降
```

FPS 参考仍为约 `64.7`，但不设武断硬阈值。

#### C. 非 LVGL 回归什么时候才需要重跑

只有本轮真正修改以下任一合同才要求重跑对应模块：

- SPI5/LCD BSP owner 或 DMA 配置；
- DMA2D ownership/cache maintenance；
- MPU/scatter/WT/WB/NC SDRAM；
- Camera/UART shared DMA buffer；
- App page scheduler/cooperative service。

纯 LVGL scene 控制、对象/animation/render 优化不再默认触发 Camera/UART/LCD 全套重复测试。

### 20.9 RC2 之后的开发优先级

Stage-20 的 30/35/60 s release 数据已经证明性能链稳定。RC2 只需完成正常 `scene 8` 锁定产品路径这一条短门禁；通过后：

1. **停止继续为了 0.x FPS 改 SPI/DMA/LVGL 内部路径。** 当前 240x320 RGB565@80Mbit/s 已接近物理 transport ceiling；
2. 后续优化必须由真实产品 UI 需求驱动：input-to-photon latency、页面切换 latency、CPU idle/headroom、功耗、长期热稳定、真实业务 widget 组合；
3. 若引入新的复杂 UI，不自动套用 Stress 专用 Ultra/Direct。只有其 animation/list/render contract 被单独证明时才允许专用 fast path；通用 product policy 可以继续复用；
4. 若未来改 LVGL 版本，必须重新审计所有 private ABI 依赖、Ultra animation state、DMA2D draw unit dispatch、FULL invalidation semantics；不能因为 API 名字相同就假定 9.5.0 的 fast path 可直接迁移；
5. 若未来切换 PARTIAL/DIRECT render mode，Stage-9/20 FULL invalidation batching 必须自动退出或重新设计；当前 release contract 明确是 FULL double-buffer。

### 20.10 接手人注意事项——当前一句话规则

> **历史 RC2 交接语句（已由 20.14 Production baseline 覆盖）：当前基线是 Stage-20 RC2：硬件继续保持 480/240/280/160 MHz、SPI5 80M + FTH4 + packed DMA、WT/WB/NC ownership 不变；普通 LVGL 默认使用 stock DMA2D + FULL invalidation batching + 15 ms timers + deadline gate + wire pipeline + SPI EOT chain，普通 Stress scene 8 再叠加已验证的 128 WB-SDRAM sprites + Direct-RGB565 + exact-363 Ultra；`lvgl scene N` 必须锁定手工场景，`lvgl scene auto` 才恢复 6 s 轮播；历史 benchmark 保持可回归，日常发布验证聚焦 LVGL 的 `health=0 + scene8 产品路径 + 短 release gate`，不再为零点几 FPS或已验证的非 LVGL 模块重复长测试。**

### 20.11 Stage-20 RC1 最新真机闭环：LVGL core release gate 已通过（2026-08-29）

项目所有者已经在真实 STM32H743XIH6 + ST7789 显示链上完成 Stage-20 RC1 的两轮 `release` benchmark。**这批结果正式覆盖本节旧的“Stage-20 尚无真机数据”状态。**

#### A. 60 s 主发布性能门禁

```text
lvgl bench opt release 60
elapsed=60003ms
frames=3888
FPS avg/min/max=64.7/61.6/66.0
PASS=1

handler calls=7731 avg=3885us max=17026us handlerCPU=50.0%
flush req/sub/done/defer/err=3891/3890/3890/15124937/0
lcdErr=0

DMA2D native handler-hit/err/busy=3891/0/0
bridge calls=3890 avg/max=1878/1879us

ANIM-INV-BATCH calls/fullInvalidate/fallback=3870/3870/0
DIRECT-RGB565 marker/blend/err=3861/494208/0
DIRECT cpu avg/max=2099/2317us waitAvg=1911us
ANIM-ULTRA ticks/revalidate/fallback/seen=3870/30/0/10890

WIRE-PIPE accept busy/idle=3880/10
queuedStart=3879 queueFull=0 drop=0

SPI-FAST frame avg/max/ideal=15419/15429/15360us
phase cmd/pixel/gap=15/15397/7us
pixelEff=79807kbit/s
kernel/baud=160000000/80000000Hz
FTH=4 DMA=4->4B pack=4x fifo=1 MB/PB=4/1
HALerr=0 DMAerr=0 fastErr=0

CHURN-FAST rebuild/bulkDelete/scanlessStart/invBatch/fallback=29/29/10527/29/0
phase del/clean/build avg=450/1394/12155us
churn avg/max=14092/14124us

heap free=4251548 -> 4251916
heap min=4251548
largest block=127424 -> 127424
stress-min obj/anim=146/363
integrityFail=0
RELEASE-RC20 pass=1
```

#### B. 30 s 重复性验证

同固件紧接着再次运行：

```text
lvgl bench opt release 30
elapsed=30000ms
frames=1943
FPS avg/min/max=64.7/61.6/66.0
PASS=1
handler avg=3884us
handlerCPU=50.0%
SPI frame avg/max=15419/15428us
pixel=15397us
pixelEff=79807kbit/s
CHURN fallback=0
ANIM-ULTRA fallback=0
DIRECT err=0
WIRE drop=0
HALerr/DMAerr/LCDerr=0
heap/integrity stable
```


#### C. 35 s RC20 复测与 normal scene 8 控制面问题

项目所有者随后又完成一次 `lvgl bench opt release 35`：

```text
elapsed=35000ms
frames=2267
FPS avg/min/max=64.7/61.8/66.0
PASS=1
handler avg=3890us / handlerCPU=50.1%
SPI frame avg/max=15419/15428us
pixel=15397us / pixelEff=79807kbit/s
CHURN rebuild=17 fallback=0 churn avg/max=14133/14226us
ANIM-ULTRA fallback=0
DIRECT err=0
WIRE drop=0
HALerr/DMAerr/LCDerr=0
heap/integrity stable
```

这使 30/35/60 s 三个窗口的核心指标全部重合，进一步证明没有必要再用 120 s 长跑作为日常 LVGL release gate。

同一次测试前执行 `lvgl scene 8` 后，命令打印了 Stress Mixer，但稍后 `status` 已显示 `scene=1 Equalizer`。
结合源码可以确定：`LVGL_Demo_SelectScene()` 完成了手工 rebuild，但 `LVGL_Demo_Service()` 的 6 s auto-scene timer 仍继续推进。
因此该日志**不能作为 normal scene 8 Direct/Ultra 产品路径失败证据**；它只是暴露 RC1 的手工 scene 未锁定控制面问题，RC2 已专门修正。

30 s 与 60 s 的关键指标几乎重合，因此可以锁定以下结论：

1. **RC20 完整 LVGL release profile 已由真机证明成立。** 146 objects、363 个真实 `lv_anim_t`、2 s full-tree churn、FULL DBUF、native DMA2D、Direct-RGB565、Ultra、wire pipeline、SPI EOT chain、FTH4 packed feed、真实 ST7789 present 全部同时工作，并非单独实验路径拼出的“理论组合”。
2. **当前平均 FPS 已基本贴住 80 Mbit/s full-frame transport ceiling。** 实测 SPI transaction `15.419 ms` 对应约 `64.86 frame/s` 的线速上限；Stress Mixer 达到 `64.7 FPS`，继续为了零点几 FPS 修改 SPI/DMA/LVGL 私有路径已经没有工程收益。
3. **FTH4 feed 已接近理想线速。** pixel phase `15.397 ms` 相对纯 153600 B / 80 Mbit/s 的 `15.360 ms` 只多约 `37 us`，`pixelEff ~=79.807 Mbit/s`。Stage-17 的 20.5 ms feed starvation 已彻底消失。
4. **2 s churn 不再造成明显 producer starvation。** rebuild 已稳定在约 `14.1 ms`，低于单个 SPI frame transaction；29 次完整 rebuild 中 bulk delete / scanless start / invalidation batch 全部命中且 fallback=0。
5. **heap 没有持续下降或碎片化趋势。** 60 s 中 min 与 before 一致，after 反而略高，largest block 保持 `127424`，`integrityFail=0`。
6. `flush defer` 在 15 ms producer cadence 快于约 15.419 ms transport 时会出现很大的 cooperative retry 计数，**它不是丢帧或 owner failure**；真正的错误门禁仍是 `flush err=0`、`WIRE queueFull/drop=0`、SPI/HAL/DMA/LCD error=0。后续不要为了把 `defer` 数字做小而破坏 backpressure 语义。
7. 60 s `min FPS=61.6` 与 2 s churn / animation rebuild / sampling phase 有关；由于平均值、max、transport timing、drop/error 和 heap 均稳定，它当前不构成 release failure。若真实产品有严格 frame-deadline/jank 指标，应另建立 frame-time percentile / input-to-photon 门禁，而不是用 500 ms FPS min 代替。

### 20.12 当前发布状态：LVGL core 已通过，RC2 只剩正常 scene 8 锁定门禁

截至这次真机回传，已经完成：

- Stage-19 LCD transport：FTH4、packed DMA、80 Mbit/s，独立 LCD 约 64.1 FPS，0 error；
- Stage-20 `lvgl bench opt release 60`：**PASS=1 / 64.7 FPS**；
- Stage-20 `lvgl bench opt release 30` 重复：**PASS=1 / 64.7 FPS**；
- 60 s 内 29 次 146/363 full-tree churn 全部成功，fallback/error/integrity=0；
- SPI / DMA2D / wire ownership / heap 在 release benchmark 窗口内均已真机闭环。

因此 **LVGL core release gate 可以视为已通过**。从现在开始禁止再为零点几 FPS新增 Stage-21 性能 fast path，除非新的真实产品 UI 数据证明存在毫秒级瓶颈或 correctness 问题。

项目所有者已明确说明：本轮不需要重复 Camera/UART/LCD 等已经完成过的整机测试，当前发布收尾只聚焦 LVGL。
因此 RC20 性能代码保持冻结，不再追加 Stage-21 性能实验。

RC1 日志同时暴露了唯一一个仍值得发布前修正的 LVGL 控制面问题：执行 `lvgl scene 8` 后 Demo 的 6 s auto-scene 仍会继续运行，导致稍后 `status` 可能看到其它 scene。
RC2 只修正这一点，不改任何 render/animation/SPI/DMA2D 性能算法：

- `lvgl scene N`：手工场景锁定，`auto=0`；
- `lvgl scene auto`：恢复 6 s 自动轮播，`auto=1`；
- benchmark 自己仍锁定 Stress Mixer；
- `status` 显示 `LVGLDEMO ... auto=0/1`。

RC2 上板后的**最小最终 LVGL 门禁**：

```text
lvgl scene 8
# 等待 >6 s
status
```

要求 scene 仍为 8、`objects/anims=146/363`、`auto=0`、`release/stress/direct/cache/fallback=1/1/1/1/0`、`health=0`。
由于 RC2 不修改性能链，Stage-20 已完成的 30/35/60 s `release` PASS 可以继续作为性能发布证据；若希望做一次编译后快速 sanity，只需 `lvgl bench opt release 15`，不要求更长时间。

只有这条普通 scene 8 产品路径也通过后，才把 Stage-20 RC2 标记为 LVGL Production baseline；后续 LVGL 性能工作必须由真实业务 UI 的 latency/headroom 问题驱动。

### 20.13 Stage-20 RC2：manual scene pin / LVGL-focused release polish（2026-08-29）

RC2 不修改任何已经真机验证的性能参数。相对 RC1 仅修改 `lvgl_demo.c/.h` 与 `app.c` 的 Demo 控制面：

1. 默认启动仍允许 6 s scene auto-rotation；
2. UART `lvgl scene N` 成功后设置 `auto_scene=0` 并锁定 N；
3. `lvgl scene auto` 显式恢复 auto-rotation，并从当前时刻重新计 6 s；
4. `LVGL_Demo_Service()` 只有 `auto_scene=1 && !benchmark_mode` 才能自动切场景；
5. `LVGL_DemoStats` 使用原保留字节公开 `auto_scene`，不增加结构体容量；
6. `status` 增加 `LVGLDEMO ... auto=...`，让手工 scene 是否被锁定成为硬可观测事实；
7. benchmark 进入/退出逻辑不改变 auto-scene 标志，因此退出后仍恢复用户进入 benchmark 前的手工/自动选择语义。

该修改不触碰 `.ioc`、scatter、MPU、SDRAM、SPI5、DMA1、DMA2D、LCD BSP、framebuffer 或 LVGL allocator，因此不触发非 LVGL 模块重复回归。

### Stage-20 RC2 Build Fix1 — auto-scene state declaration (2026-08-29)

首次 ArmClang V6.24 Rebuild All 暴露 RC2 scene-pin 控制面的一处纯编译遗漏：`lvgl_demo.c` 已在
`LVGL_Demo_Init/Service/SelectScene/SetAutoScene/GetStats` 中使用文件级状态 `s_auto_scene_enabled`，但 RC2 打包时漏掉了
对应的 `static uint8_t` 声明，导致 8 个 `use of undeclared identifier 's_auto_scene_enabled'` 编译错误。

Fix1 仅在现有 Demo 文件静态状态区补入：

```c
static uint8_t s_auto_scene_enabled;
```

不改变 SPI5/FTH4/packed DMA、DMA2D、Direct-RGB565、Ultra、15 ms timer、wire pipeline、churn-fast、MPU、SDRAM、
`.ioc` 或 benchmark 性能语义。`LVGL_Demo_Init()` 仍显式把该状态设为 1；手工 `lvgl scene N` 设为 0，
`lvgl scene auto` 再设为 1。benchmark 只通过 `s_benchmark_mode` 暂停自动轮播，不覆盖该 flag，因此退出后保留进入 benchmark 前的
手工锁定/自动轮播状态。

本 Fix1 的验证重点只有 ArmClang V6.24 `Rebuild All` 必须恢复为 0 error，然后执行最短 LVGL 控制面检查：

```text
lvgl scene 8
# 等待超过 6 秒
status
```

应仍保持 `scene=8/8 Stress Mixer auto=0`。本修复不要求重复此前已通过的 30/35/60 s release 性能测试。


## 20.14 Stage-20 RC2 Fix1 最终真机闭环：升级为 LVGL Production baseline（2026-08-29）

RC2 Fix1 完成 ArmClang V6.24 Rebuild 后，项目所有者执行了本轮约定的最小 normal scene 8 产品路径门禁。结果如下：

```text
lvgl scene 8
# 等待超过原 6 s auto-scene 周期
status

[STATUS] LCD ... GUI[8]=Stress Mixer ... errors=0 auto=0
[STATUS] LCD SPI5 kernel/baud=160000000/80000000Hz
         feed FTH=4 DMA=4->4B pack=4x fifo=1 MB/PB=4/1
         HALerr/last=0/0x00000000 DMAerr/last=0/0x00000000
[STATUS] LVGL RC20 configured=1 health=0x00000000 applyFail=0
         generic inv/gate/timer/wire/spi=1/1/15/1/1
         demo release/stress/direct/cache/fallback=1/1/1/1/0
[STATUS] LVGL DMA2D ... native hit/err/busy=1932/0/0
         flush ... err=0
[STATUS] LVGL Stage12 direct=1 marker/blend/err=1931/247168/0
         timerGate=1 ... highRate=1/15ms
[STATUS] LVGL Stage13 ultra=1 ticks/reval/fb/seen=1931/1/0/363
[STATUS] LVGL Stage14 wirePipe=1 ... queueFull=0 drop=0
[STATUS] LVGL Stage15 spiFast=1 active=1 ... err=0
[STATUS] LVGLDEMO init=1 scene=8/8 Stress Mixer auto=0
         objects=146 anims=363 ... batch=0/1
[STATUS] PERF fps=64.8 pixelDMA=1
[STATUS] STACK ... guard=1
```

该结果闭环了 RC2 唯一剩余的 LVGL 发布控制面问题：

1. `lvgl scene 8` 在等待超过旧 6 s 自动轮播周期后仍保持 `scene=8/8`，证明 manual scene pin 生效；
2. `auto=0`，不会再被 Demo service 自动覆盖；
3. normal 产品态不是 benchmark，仍保持完整 `objects/anims=146/363`；
4. `demo release/stress/direct/cache/fallback=1/1/1/1/0`，证明 normal Stress scene 已真正进入发布 profile、Direct-RGB565 与两套 sprite cache 都成立，且无降级；
5. `direct=1`、`marker/blend/err=1931/247168/0`，128-sprite Direct compositor 在普通产品路径真实运行；
6. `ultra=1`、`fallback=0`、`seen=363`，exact-363 Ultra 在普通产品路径真实运行；
7. `health=0x00000000`、native DMA2D err/busy=0/0、flush err=0、wire drop=0、SPI fast err=0、HAL/DMA/LCD error=0；
8. 正常 scene 8 实时 `PERF fps=64.8`，与已验证 `release 30/35/60` 的 64.7 FPS 基本一致，说明 benchmark 与 normal 产品路径已经收敛到同一性能级别。

因此截至本节，Stage-20 RC2 Fix1 正式升级为：

> **STM32H743XIH6 LVGL Production baseline — Stage-20 / LVGL 9.5.0 / 240x320 RGB565 / SPI5 80 Mbit/s / FTH4 packed feed**

当前 LVGL 发布事实：

```text
normal Stress scene 8 ~= 64.8 FPS
release benchmark      ~= 64.7 FPS (30/35/60 s 均 PASS)
LCD transport          ~= 64.1 FPS
SPI frame              ~= 15.419 ms
SPI pixel              ~= 15.397 ms
pixel effective rate   ~= 79.807 Mbit/s
Stress objects/anims   = 146 / 363
health                 = 0x00000000
```

### Production 冻结规则

从本节开始：

- **不再创建 Stage-21 只为追求零点几 FPS 的性能实验。** 当前 full-frame 240x320 RGB565@80 Mbit/s 已基本达到物理 transport ceiling；
- Stage-20 Production 的 SPI5/FTH4/packed DMA、WT/WB/NC ownership、FULL invalidation batching、15 ms timers、deadline gate、wire pipeline、SPI EOT chain、Stress Direct-RGB565/Ultra/sprite cache 均视为已验证冻结合同；
- 历史 `bench/cache/threshold/residual/tiles/batch/direct/max/ultra/pipe/fastspi/churnfast/sat15/release` 保留用于回归与诊断，不代表需要日常重复测试；
- 正常开发只在修改 LVGL 核心显示/animation/render/ownership 路径后运行短 `lvgl bench opt release 15` 或针对性测试；普通业务页面修改按实际需要验证，不再机械重复长 benchmark；
- 后续优化只有在真实产品 UI 出现明确的 latency、CPU headroom、memory、视觉或 correctness 问题时才开启新阶段；
- 若升级 LVGL、改变 render mode、LCD 分辨率/像素格式、SPI 时钟、DMA/MPU/cache ownership，则 Production baseline 必须重新建立。

### 接手人注意事项——当前一句话基线

> **Stage-20 RC2 Fix1 已由真机升级为 LVGL Production baseline：normal scene 8 锁定后保持 146 objects / 363 animations、Direct=1、Ultra=1、health=0、约 64.8 FPS；release 30/35/60 s 均约 64.7 FPS PASS；SPI5 80M + FTH4 packed feed 约 15.419 ms/frame。除非真实产品需求证明存在新瓶颈，否则冻结当前 LVGL 性能路径，不再为零点几 FPS增加复杂度。**

## 20.15 Stage-20 Production Hardening Candidate R1：发布前静态审计、精简与边界修复（2026-08-29）

本轮不再追求 FPS，也不创建 Stage-21 性能实验。审计基线就是 20.14 已真机确认的 Stage-20 Production：normal Stress scene 8 约 64.8 FPS、`release 30/35/60` 约 64.7 FPS，SPI pixel 约 15.397 ms，`health=0`。目标只有三项：**删除可证明无用的项目内接口、降低重复/歧义代码、修正极低概率但合同上真实存在的错误边界。**

### 20.15.1 审计范围与保守删除原则

已对精简包全部 **27 个 `.c/.h`** 做 owner/API/ISR/cache/边界静态复核，并对 Production LVGL/LCD 热路径做逐函数 diff 审查。删除遵循“能证明无项目内调用、且不是 HAL/Arm ABI 回调合同”原则；不能因为符号只出现一两次就机械删除。

本轮删除的无引用包装 API/计数只有：

```text
LVGL_Benchmark_StartOptimized
LVGL_Benchmark_GetProfileResult
LVGL_Demo_IsAutoSceneEnabled
LVGL_Demo_IsReleaseOptimizationEnabled
LVGL_Demo_IsReleaseStressOptimized
LCD_GetWirePipelineQueuedAcceptCount + 对应 queued-accept 累计变量
```

项目内没有任何调用者；现有命令、status、release gate 均不依赖它们。HAL callback、Arm `$Sub$$` fault hook、C library retarget、CubeMX MSP callback 等由库/启动代码间接调用的 ABI 入口全部保留。

历史 `cache/threshold/residual/tiles/batch/direct/max/ultra/pipe/fastspi/churnfast/sat15/release` benchmark **没有删除**：它们仍能从 UART 显式调用，是问题回归/消融工具，不属于死代码。Stage-11 的 307200 B WT ARGB8888 batch layer 也因此仍有 `opt batch` 的真实使用者；当前先保留，不为了节省约 300 KiB SDRAM 破坏历史诊断能力。

### 20.15.2 可读性/维护性重构（不改变产品语义）

1. animation timer 原来在 stock、FULL-batch fallback、screen-null fallback、正常 batch 四处复制 `Ultra -> stock fallback -> fast-restart -> post callback` 流程；现在统一成 `lvgl_anim_advance_once()`，减少未来只修一条分支导致语义漂移的风险。
2. DMA2D 10 ms DWT timeout 原来有 3 份 `SystemCoreClock / (1000 / timeout_ms)`；统一成 64-bit、向上取整、饱和的 `lvgl_timeout_cycles_from_ms()`，不再隐含“timeout 必须整除 1000”的前提。
3. Product-facing UART/status/注释统一使用 `Production/PROD`；内部 `LVGL_BENCHMARK_OPT_RELEASE_RC` 和 `rc` CLI alias 暂时保留兼容，避免为纯命名大面积改动已验证代码。
4. Direct 产品路径与 Stage-5B cache-aware 诊断路径的 owner 重新分离，见下一节。

### 20.15.3 修复 A：Production Direct 只拦截 synthetic marker，普通 DMA2D task 回归 stock dispatch

旧 Production 虽然 `LVGL_PortDma2dOptimization.flags=0`，但 scene 8 开启 Direct 后，为了识别 synthetic marker，整个 DMA2D `dispatch_cb` 实际挂到了 Stage-5B `cache_aware_dispatch`。真机没有出现错误，但代码合同存在歧义：**“stock DMA2D policy” 与实际 dispatch owner 并不完全一致。**

R1 新增 `lvgl_dma2d_direct_marker_dispatch()`：

- 若上一笔 native DMA2D 仍 busy，保持 LVGL 9.5 polling 语义并返回；
- 完成上一笔时只做 stock 等价的 post-invalidate + task FINISHED；
- peek 到 Direct synthetic marker 时执行 128-sprite Direct-RGB565 compositor；
- **其它普通 fill/image task 原样交给安装时保存的 LVGL 9.5 stock `dispatch_cb`**；
- Stage-5B cache-aware wrapper 只在显式历史 `cache/both` 诊断模式使用。

这样 Production `flags=0` 的含义在实现层也变成“stock DMA2D + 唯一 Direct marker 例外”，更易读、更容易在升级 LVGL 时审计。

### 20.15.4 修复 B：SPI-FAST late-error 不再可能从 IRQ 进入 HAL abort/recovery

旧 fast EOT 最终 phase 会在 IRQ 中调用 `lcd_release_transaction()`。正常路径只是释放 ownership；但如果极窄窗口内 sticky error 已经在最终 EOT precheck 之后锁存，旧 helper 的 late-error 分支会执行 `HAL_SPI_Abort()`、drop/retry/error recovery。也就是说，**正常实板从未触发的异常边界仍可能违反“SPI-FAST IRQ 只做 bounded bookkeeping + non-blocking phase start，复杂恢复只在主循环”的长期合同。**

R1 把 release 增加 `defer_late_error` 上下文：

- fast IRQ 发现 late error：不清 `s_dma_busy`、不释放 active framebuffer、不拉高 CS、不调用 HAL abort；只发布 sticky ERROR；
- `LCD_Service()` 在主循环统一进入现有 `lcd_abort_transaction()`；
- cooperative 非 fast 路径仍保持原有同步 release/recovery 语义。

同时 fast frame timing 改为**先确认 ownership 成功释放，再提交该帧 timing 统计**；错误帧不会再被短暂计入 `frames_completed/frame avg`。

### 20.15.5 修复 C：queued-frame IRQ handoff 首阶段启动失败也只 defer 给主循环

SPI-FAST 最终 EOT 释放 A 后，会直接尝试启动已经准备好的 B 的 CASET DMA。旧 `lcd_try_present_internal_frame()` 若首阶段 DMA 启动失败，会直接调用 `lcd_abort_transaction()`；从 fast IRQ 调用时同样可能把 HAL abort/retry 带入 IRQ。

R1 给私有 present/queued-start helper 增加 `defer_start_error`：fast IRQ 中失败只发布 ERROR 并保持 ownership，主循环统一 abort；main-context 调用仍走原错误路径。正常成功 handoff 的指令/ownership 次序不改变。

### 20.15.6 修复 D：packed DMA 的 burst backing 合同从“注释假设”提升为编译期 + 运行期验证

Production SPI5 TX 为 `MSIZE=WORD + MBURST=INC4`，因此命令/窗口源地址按 **16-byte burst block** 对齐并提供 backing。R1：

- 把 `s_dma_window` 的编译期断言从“Y offset 后至少 4 B”加强成“Y offset 后至少完整 16 B”；
- `lcd_start_bytes()` 先读回真实 `MSIZE x MBURST` 得到 required alignment；
- 地址必须满足完整 burst alignment；
- DMA source 可达性验证长度至少覆盖一个完整 burst block，而不仅是逻辑 TSIZE 或一个 MSIZE item。

这不会改变 FTH4/packing/NDTR，只是让 Stage-17/19 已验证的物理 backing 前提成为机器可检查合同。

### 20.15.7 明确未改变的冻结项

R1 **没有修改**：

```text
STM32H743XIH_fixed.ioc
STM32H743XIH6_FK743.sct
CPU 480 MHz / HCLK 240 MHz
FMC 280 MHz / SDRAM ~140 MHz
SPI45 kernel 160 MHz / SPI5 80 Mbit/s
FTH4 / DMA 4x packed / FIFO FULL / MBURST INC4
8 MiB WT + 20 MiB WB + 4 MiB NC SDRAM ownership
LVGL FULL DBUF / RGB565
15 ms anim/refr cadence
FULL invalidation batching / timer gate
wire pipeline / SPI EOT chain
Stress 146 objects / 363 real animations
sprite atlas / Direct-RGB565 / Ultra contracts
```

也没有新增 `.c/.h`、脚本、`.extSettings`、第二工程或大 buffer。

### 20.15.8 R1 验证要求：只做短 LVGL gate

因为 R1 修改了 Direct dispatch wrapper 和 LCD 错误边界，旧 Production 真机数据仍是**基线证据**，但不能直接宣称 R1 已真机验证。项目所有者已明确不重复其它模块测试，因此 R1 只要求：

```text
# 1. Keil ArmClang V6.24 Rebuild All：0 error / 0 warning（若原工程本来有既知 warning，则不得新增）

lvgl scene 8
status

# 2. 建议一次短 release sanity；不需要 30/60/120 s
lvgl bench opt release 15
status
```

正常 scene 8 要求 `health=0`、`objects/anims=146/363`、Direct=1、Ultra=1、native err/busy=0/0、flush err=0、wire drop=0、SPI/HAL/DMA/LCD error=0。短 release 只用于确认 marker-only wrapper 没有改变已验证链路；性能只需接近 Production 基线，不设置新的 FPS 竞赛目标。

R1 通过后，直接把本 hardening tree 作为新的 Production 源码基线；**不再创建 Stage-21。**


## 20.16 Stage-20 Production Lifecycle Hardening Candidate R2：normal auto-scene TLSF corruption 修复（2026-08-29）

### 20.16.1 真机问题与判断边界

Hardening R1 已完成短真机门禁：normal `scene 8` 为约 64.9 FPS、`health=0`，`release 15` 为 64.7 FPS / `PASS=1`，Direct/Ultra/SPI/DMA2D 均无 error。随后项目所有者发现的是**另一条 normal Demo 生命周期路径**：

```text
输入：lvgl
保持 Demo 6 s 自动轮播
约 3 分钟后在进入 Motion Cards / demo_scene_cards() 创建对象时卡死
LVGL builtin TLSF 断言：
    block_trim_free(): block_is_free(block) && "block must be free"
```

LVGL 9.5 `lv_tlsf.c` 的该断言发生在 allocator 已从 free-list 找到一个 block、准备切分给新 allocation 时；因此其含义是“**free-list 中的 block 元数据已经与 used/free flag 不一致**”。这类断言通常是更早发生的 allocator metadata corruption / use-after-free / 越界写的暴露点，不能因为调用栈停在 `demo_scene_cards()` 就直接把 Cards 的第一笔 `lv_obj_create()` 当成根因。

本项目还有一个关键 A/B：`release` benchmark 可长时间通过，但它的 2 s churn 是 Stress->Stress 扁平压力树，而且 Stage-18 已经在重建前使用 `lv_anim_delete_all()`；normal auto carousel 则会反复删除 Cards 这类“父 card + 子 label”的嵌套树，并依赖每个 widget destructor 中的 `lv_anim_delete(obj,NULL)`。因此旧 benchmark **不能证明 normal scene teardown 的 allocator 交错安全**。

### 20.16.2 R2 修复原则：先 detach animation，再递归 delete widget

R2 不 patch/复制 LVGL Pack，不修改 TLSF，也不关闭 assertion。修复集中在 `App/LVGL/lvgl_demo.c`，使用 LVGL 9.5 public API：

```text
normal scene switch
    -> disable old Stress Direct marker / Ultra owner
    -> inspect current Demo animation ownership
    -> detach Demo animations while every widget pointer is still valid
       -> exact exclusive ownership: lv_anim_delete_all()
       -> otherwise: recursively lv_anim_delete(obj,NULL) only for s_root subtree
    -> lv_obj_clean(s_root)
    -> reset old scene state
    -> prepare new Stress Direct assets/marker if target is scene 8
    -> build new scene
    -> exact-363 target才重新启用 Ultra
```

这样把两类 allocator free 分成两个明确阶段：

1. animation descriptor/list node free；
2. object/style/event/children-array recursive free/realloc。

不再让 normal scene teardown 中二者通过 `lv_obj_destructor -> lv_anim_delete()` 逐对象交错执行。`lv_obj_clean()` 仍然调用 stock LVGL destructor；只是此时 Demo animations 已经从 old tree 脱离，destructor 的 animation cleanup 看到的是空/已清理状态。

### 20.16.3 animation ownership 不是无条件 `delete_all`

R2 不假设以后整个产品永远只有 Demo animation。当前 Demo 的 `demo_start_anim()` 只在 `lv_anim_start()` 真成功时增加 `s_stats.animation_count`，且所有 Demo animation 都是 infinite repeat，所以 normal scene 生命周期可使用：

```text
expected = s_stats.animation_count
running  = lv_anim_count_running()
```

若：

```text
expected > 0 && running == expected
```

当前工程可证明 global animation list 与 Demo 成功创建数量一致，走一次 `lv_anim_delete_all()`，并且必须 post-check `lv_anim_count_running()==0` 才记为 bulk success。

如果未来真实产品新增其它 LVGL animation，导致 global count 与 Demo count 不相等，R2 **不会误删其它 owner**。它会遍历 `s_root` 当前子树，只调用：

```text
lv_anim_delete(obj, NULL)
```

把属于当前 Demo widget 的 animation 先 detach，然后再 `lv_obj_clean()`。这条 tree fallback 比旧“边析构 widget 边扫描/free animation”更保守，同时不抢其它模块 animation ownership。

### 20.16.4 Stress Direct/Ultra owner 顺序同时收紧

旧代码为了让新 Stress scene “出生即优化”，会在旧树 `lv_obj_clean()` 之前先调用 `demo_release_stress_prepare(target_scene)`；同步裸机调用中没有 timer re-entry，所以真机一直可工作，但 ownership 顺序不够直观：进入 scene 8 时可能出现“new Stress Direct marker 已安装，而 old non-Stress children 还没清”的短生命周期区间。

R2 改为：

```text
old Stress owner disable
old animation detach
old lv_obj_clean
    ↓
new Stress assets / Direct marker prepare
new scene build
exact 146/363 check
Ultra enable
```

性能参数、Direct compositor 算法和 normal frame path完全不变，只收紧 scene transition owner lifetime。

### 20.16.5 新 telemetry

`LVGL_DemoStats` / `status` 新增：

```text
[STATUS] LVGL sceneLife bulk/tree/fallback=.../.../...
         last=from->to
         anim exp/run/rem=.../.../...
         pre-clean-detach=1
```

当前纯 Demo auto carousel 的预期是：

- `bulk` 随 scene switch 增加；
- `tree=0`；
- `fallback=0`；
- 每次 `exp == run`；
- `rem=0`；
- 若未来另一个业务 owner 创建 LVGL animation，则 `tree/fallback` 可增加且 `rem` 允许保留其它 owner 的 animation，不代表内存错误。

这条 telemetry 是为了把 future lifecycle ownership 变成可见事实，不改变 Production health 的既有含义。

另外修正 UART 文案歧义：旧 `lvgl` 命令打印的 `auto=OFF` 实际只表示 App 页级自动轮播关闭，而 LVGL Demo 自己的 6 s scene carousel 可能仍为 ON。R2 改为显式打印：

```text
[APP] LVGL page=29 pageAuto=OFF demoSceneAuto=1
```

避免调试生命周期问题时把两套 auto owner 混为一谈。

### 20.16.6 明确未修改项

R2 不改变：

```text
.ioc / scatter / Keil project
CPU/FMC/SDRAM/SPI clocks
FTH4 + packed DMA
WT/WB/NC policy
FULL DBUF RGB565
native DMA2D / Direct-RGB565
15 ms timers / timer gate
wire pipeline / SPI EOT chain
Stress 146 objects / 363 real animations
release benchmark semantics/performance gates
Cards 的视觉/opacity/shadow/text 实现
```

特别是**没有为了暂时绕过 crash 去删除 Cards opacity/shadow、禁用 nested label 或关闭自动轮播**。如果 R2 后仍能复现，下一步才应把 normal Cards 固定场景与 group-opacity dynamic layer allocation 单独做 A/B，而不是一次修改两个变量。

### 20.16.7 R2 最小验证

因为该 bug 是 normal auto-scene lifecycle，而不是 release benchmark renderer，R2 不要求再跑 30/60/120 s benchmark。先：

```text
Keil Rebuild All
lvgl
```

然后让 normal auto carousel 覆盖原来的复现窗口；期间/结束后只需要：

```text
status
```

重点看：

```text
LVGL PROD health=0
LVGL sceneLife bulk > 0
LVGL sceneLife tree/fallback = 0/0       # 当前纯 Demo 预期
last anim exp/run/rem = N/N/0
LCD/HAL/DMA error = 0
heap free/big 无持续退化
```

若为了快速确认代码路径，前 1~2 个 scene switch 后立即 `status` 就应看到 `sceneLife bulk` 增加且 `exp/run/rem` 匹配；真正宣告“原 3 分钟 TLSF 问题关闭”仍以**同一 normal `lvgl` auto-carousel 复现条件不再触发**为准，不需要再重复 release benchmark。

R2 通过后，以本 lifecycle-hardening tree 替换 R1 作为新的 Production 源码基线。


## 20.17 Stage-20 Production Lifecycle R2 真机关闭原 TLSF 自动轮播问题（2026-08-29）

R2 已按原问题路径进行 normal `lvgl` 自动场景轮播验证，并持续运行远超旧版约 3 分钟复现点。两次长期 `status` 快照分别已经累计到：

```text
LVGL sceneLife bulk/tree/fallback=111/0/0
last=2->3 anim exp/run/rem=24/24/0
LVGLDEMO scene=3/8 Text Stream auto=1 switches=112

随后：
LVGL sceneLife bulk/tree/fallback=121/0/0
last=3->4 anim exp/run/rem=62/62/0
LVGLDEMO scene=4/8 Bubble Morph auto=1 switches=122
```

同时保持：

```text
LVGL PROD health=0
native DMA2D err/busy=0/0
flush err=0
wire drop=0
SPI fast err=0
HALerr=0
DMAerr=0
LCD errors=0
heap biggest=127424
```

因此 20.16 所述 normal scene teardown lifecycle 修复正式闭环：当前纯 Demo animation ownership 始终走 bulk detach，`lv_anim_count_running()` 与 Demo 记录数一致，detach 后 remaining=0，再进入 `lv_obj_clean()`；原 TLSF `block_is_free(block)` 断言不再复现。后续不得因为 Cards 曾是暴露点而擅自删除 Cards opacity/shadow/child label 等正常视觉语义。


## 20.18 Stage-20 Production API Consolidation Candidate R3：让后续 LVGL 开发默认吃到优化（2026-08-29）

### 20.18.1 目标：后续业务代码不再知道 Stage flag

R2 已解决当前 correctness 问题，性能也已经接近 80 Mbit/s full-frame transport ceiling。R3 **不再增加新的性能 fast path**，只收敛 Production API/配置 owner，让未来页面开发的正常模式变成：

```text
完整工程：
    App_Init()
    while(1) App_Run()
    -> 业务页面直接调用标准 LVGL 9.5 API

只抽取 LCD + LVGL 子系统：
    LCD_Init()
    LVGL_Port_Init()       # 自动进入通用 Production 默认态
    while(1) {
        LCD_Service()
        LVGL_Port_Service()
    }
```

业务代码禁止再手动打开 `invbatch/gate/pipe/fastspi/sat15` 等历史 benchmark 策略。它们继续作为 benchmark 内部 A/B 工具保留。

### 20.18.2 通用 Production owner 下沉到 `LVGL_Port_Init()`

旧 Stage-20 虽然产品启动后同样会启用全部通用优化，但配置动作由 `App_Init()` 的 `app_lvgl_release_profile_apply()` 一项项调用 Port/LCD setter。这样如果未来接手人只复用 LCD BSP + LVGL Port、或重构 App 启动流程，容易漏掉某个 flag。

R3 删除这份 App 侧第二配置流程，改成 `LVGL_Port_Init()` 成功建立 display/timer hook 后自动应用：

```text
LVGL 9.5 stock DMA2D policy
FULL animation invalidation batching
15 ms animation/display timers
timer deadline gating
one-deep wire framebuffer pipeline
SPI EOT bounded phase chaining
FTH4 + 4x packed DMA feed read-back contract
```

这里**不**自动启用 Stress 专用 Ultra/Direct：通用 Port 先把 Ultra 关闭，scene 8 仍由 Demo 在精确 146 objects / 363 animations 合同成立后单独启用。这样普通 `button/label/chart/image/arc/...` 页面得到的是安全的通用加速，不会被 Stress 私有合同污染。

### 20.18.3 Demo Production 默认也不再依赖 App setter

`LVGL_Demo_Init()` 现在把 normal Demo 的 Production Stress specialization 默认设为 ON。普通 scene 0..7 仍走 stock LVGL draw/animation；只有 scene 8 才按既有合同准备 96 styled sprites + 32 rotation sprites + Direct-RGB565，并在完整 363 animation 合同成立后启用 Ultra。

因此以后即使 App 不再调用任何 `SetReleaseOptimization(1)`，normal Stress scene 8 仍天然进入已验证产品路径。该 setter 继续保留给诊断/显式禁用，不再是正常初始化必需步骤。

### 20.18.4 单一 Production 状态 API

R3 在 `lvgl_port.h` 新增：

```c
LVGL_PortProductionStatus
LVGL_Port_GetProductionStatus(...)
LVGL_Port_IsProductionReady()
```

`LVGL_PortProductionStatus` 一次给出：

```text
configured / initialized
stock DMA2D
invalidation batching
timer gate
15 ms high-rate timer
wire pipeline
SPI fast chain
FTH4 packed-feed readback
health_mask
apply_failures
```

通用 health 的 FTH4/160M/80M/DMA packing 检查只在 Port 实现一份。App 的总 `health` 直接复用 Port health，并只增加两个高位 Demo 状态：Demo 未初始化、Demo Production scene-8 contract 失败。这样以后硬件/Port 合同变化时不需要同时修改 App 中另一份重复判断。

### 20.18.5 LVGL 内存意图别名

`bsp_memory.h` 新增：

```c
LVGL_MEM_DRAW       -> 8 MiB WT SDRAM
LVGL_MEM_ASSET      -> 20 MiB WB SDRAM
LVGL_MEM_CAPACITY   -> 20 MiB WB SDRAM
LVGL_MEM_DMA_SHARED -> 4 MiB NC SDRAM
```

后续业务开发优先表达“这个对象是什么”，而不是先记住 WT/WB/NC：

```c
static uint8_t layer[...] LVGL_MEM_DRAW;        // CPU + native DMA2D 可能混合写
static uint8_t atlas[...] LVGL_MEM_ASSET;       // 构建后只读图形资源
static State big[...]     LVGL_MEM_CAPACITY;    // 普通大状态/历史数据
static uint8_t rx[...]    LVGL_MEM_DMA_SHARED;  // DMA1/2 与 CPU 长期共享
```

当前 LVGL draw buffers/extra heap/sprite atlas/batch diagnostic storage 已改用这些意图别名；链接 section **完全没有变化**，因此 SRAM/SDRAM 实际占用不变。

### 20.18.6 明确没有做的“过度封装”

R3 不把 `LCD_Service()` 偷塞进 `LVGL_Port_Service()`，也不引入新的 `.c/.h` facade。原因是当前裸机 `App_Run()` 已有真机验证的 cooperative service 顺序；隐藏 service owner 会造成双 service/调用顺序不透明。完整产品继续使用 `App_Init()+App_Run()`；只有明确抽取子系统时才按文档显式 `LCD_Service()+LVGL_Port_Service()`。

R3 也不把 Direct/Ultra 自动套到任意业务页面：

- 普通页面自动享受 Port 通用优化；
- 大量重复 sprite/特殊固定 animation contract 若未来真实页面需要，再基于 scene 8 已验证技术做显式高级封装；
- correctness 优先，禁止用 Stress 私有假设污染任意 LVGL widget。

### 20.18.7 冻结项与最小验证

R3 不修改：

```text
.ioc / scatter / Keil project
480/240/280/160 MHz clocks
SPI5 80M / FTH4 / packed DMA
WT/WB/NC region boundary
FULL RGB565 DBUF
Direct-RGB565 / Ultra implementation
R2 scene lifecycle detach-before-clean
benchmark mode semantics
```

因此不需要重复长测。R3 只需 ArmClang V6.24 Rebuild All 后：

```text
status
lvgl scene 8
status
```

重点确认新状态行：

```text
LVGL PROD ready=1 health=0 portHealth=0 applyFail=0
stock/inv/gate/timer/wire/spi/feed=1/1/1/15/1/1/1
scene 8 objects/anims=146/363
Direct=1 Ultra=1 fallback=0
```

如需额外确认 benchmark override/restore 未受接口收敛影响，最多补一次 `lvgl bench opt release 15`，不是日常硬门禁。


## 20.19 Stage-20 Production 接手体验 Consolidation Candidate R4（2026-08-29）

### 20.19.1 目标：普通业务代码从 API 层面看不到 Stage tuning

R3 已把通用 Production defaults 下沉到 `LVGL_Port_Init()`，但 `lvgl_port.h` / `lvgl_demo.h` 仍公开大量 Stage-5~18 setter、profiler、Direct compositor 和 benchmark API。后续接手人即使不需要它们，IDE 自动补全仍会展示这些符号，容易产生“是不是还要手工开某个 flag”的误解。

R4 不删除历史 benchmark 能力，而是增加**头文件可见性隔离**：

```text
普通业务编译单元：
    不定义内部宏
    -> 只看到稳定 Production API

Port/Demo/App integration/benchmark 实现：
    LVGL_PORT_INTERNAL_DIAGNOSTICS=1
    LVGL_DEMO_INTERNAL_DIAGNOSTICS=1
    -> 才能看到历史 Stage tuning/统计接口
```

内部宏不是用户配置项，也不得写入 `.ioc`/Keil global define。只在需要访问内部诊断 API 的少数 `.c` 文件 include 前局部定义。

### 20.19.2 `LVGL_Port_Init()` 变成“成功即 Production ready”

R4 将：

```c
void LVGL_Port_Init(void);
```

收敛为：

```c
uint8_t LVGL_Port_Init(void);
```

返回 1 的合同是：

```text
LVGL core initialized
display created
WT allocator/draw-buffer policy valid
DMA2D hook valid
Production defaults applied
15 ms / batching / gate / wire / SPI-fast enabled
160/80 MHz + FTH4 + packed DMA runtime truth valid
health_mask == 0
```

已初始化后再次调用不会重复 `lv_init()`，只返回当前 `LVGL_Port_IsProductionReady()`。原有把函数作为普通 statement 调用的 C 代码仍可忽略返回值；新集成代码推荐直接检查返回值。App 自己也改成**Port 未 ready 就不创建 Demo**，避免“LVGL core 勉强起来但 Production 配置漂移时仍继续跑 UI”的降级假成功。

### 20.19.3 Demo Production 状态也只有一个 owner

新增公开：

```c
LVGL_DemoProductionStatus
LVGL_Demo_GetProductionStatus(...)
LVGL_Demo_IsProductionReady()
```

状态显式包含 `stress_optimized/direct_ready/tile_cache_ready/ultra_ready/fallbacks`。App 不再自己知道 Ultra 内部 setter/contract，也不复制 scene-8 判断；它只读取 `LVGL_Demo_IsProductionReady()`。因此以后 Stress 专项实现若变化，只修改 Demo 一处。历史 `LVGL_DemoReleaseStats/GetReleaseStats/SetReleaseOptimization` 继续仅在 internal diagnostics 区保留兼容。

### 20.19.4 业务代码的推荐 include 边界

以后新业务页面默认：

```c
#include "lvgl.h"
```

只有声明大静态资源时额外：

```c
#include "bsp_memory.h"
```

普通页面**不 include**：

```text
lvgl_port.h       # 除非系统集成/health 查询
lvgl_demo.h       # 除非主动控制项目 Demo
lvgl_benchmark.h  # 只属于诊断/回归
lcd.h             # 页面不拥有 SPI/framebuffer
```

这样“享受优化”和“理解优化内部实现”被彻底解耦：页面只写标准 LVGL，Port/BSP 自动负责已验证显示基础设施。

### 20.19.5 没有泛化 Stress 私有 Direct/Ultra

R4 仍然不把 128-sprite Direct compositor 或 exact-363 Ultra worker自动套到任意页面。它们依赖严格对象/animation合同，强行透明泛化会把 correctness 风险转嫁给业务开发。普通页面自动拿到的是已经验证为**通用安全**的优化；如果未来真实页面证明大量重复 sprite 是瓶颈，再单独设计明确的高级 opt-in API。

### 20.19.6 冻结项与验证边界

R4 不修改 `.ioc`、scatter、Keil 工程、SPI/FTH4/DMA packing、DMA2D ownership、WT/WB/NC、Direct 算法、Ultra 算法、R2 lifecycle teardown 或 benchmark 性能语义。它是 API visibility/owner/初始化返回语义收敛版本，不是新性能 Stage。

当前**已真机验证基线仍是 R2**；R4 必须先完成 ArmClang V6.24 Rebuild。因为 `LVGL_Port_Init()` 声明从 void 改为 `uint8_t` 且头文件内部 API 被条件隐藏，编译通过本身就是关键门禁。真机只需短检查：

```text
status
lvgl scene 8
status
```

目标：`LVGL PROD ready=1 / health=0 / portHealth=0`，普通 scene 8 保持 146/363、Direct/Ultra ready、无 fallback。无需重复长 benchmark。


## 20.20 Stage-20 Production Safe-Path + Static Audit Candidate R5（2026-08-29）

### 20.20.1 本轮目标：让“只写标准 LVGL”不仅简单，而且默认走正确路径

R4 已经完成 API visibility 收敛，但静态审计发现几个边界仍会让后续接手人在**完全照文档接入**时遇到半成功状态。R5 不追求新的 FPS，不修改 Stage-20 已验证快路径；只修复“初始化/独立抽取/失败降级/公开 BSP 边界”的 correctness 与接手体验。

普通业务页合同保持不变：

```c
#include "lvgl.h"

/* 标准 LVGL widget/style/event/animation API */
```

通用优化仍全部由 `LVGL_Port_Init()` / LCD BSP 自动拥有；Stress scene 8 的 Direct/Ultra 仍只属于 Demo 专项。

### 20.20.2 修复：`INIT_OK` 不再早于 Production health 发布

R4 源码虽然 `LVGL_Port_Init()` 最终返回 `LVGL_Port_IsProductionReady()`，但旧实现会在调用 `lvgl_apply_production_defaults()` **之前**先写：

```text
s_initialized = 1
s_init_status = INIT_OK
```

如果 defaults 或 runtime read-back 失败，调用者会得到返回值 0，但 `GetInitStatus()` 仍可能显示 `INIT_OK`，形成“返回失败、状态却成功”的诊断矛盾。R5 改为：

```text
core/display 建立
-> apply Production defaults
-> health read-back == 0
-> 才发布 INIT_OK 并返回 1
```

失败时使用 `LVGL_PORT_INIT_PRODUCTION_DEFAULTS_FAILED=12`，不得启动业务 UI。仍保持原 sticky 语义：一旦已经执行过 `lv_init()` 后出现半初始化失败，不自动重复 `lv_init()`；真正恢复仍以重启/修正配置为主。

### 20.20.3 修复：standalone `Init()+Service()` 现在真的能工作

本文 0 节/R3 已明确给出独立抽取合同：

```text
LCD_Init()
LVGL_Port_Init()
while (...) {
    LCD_Service()
    LVGL_Port_Service()
}
```

但旧 Port 初始化把 `s_active` 留为 0，只有完整 App 的页面调度会额外调用 `LVGL_Port_SetActive(1)`；因此按文档抽取 LCD+LVGL 时，`LVGL_Port_Service()` 会一直在 active gate 返回，页面初始化成功却不推进 timer/render。

R5 规定：**成功的 `LVGL_Port_Init()` 默认 active**。完整 App 仍在 DSP/Camera/其它 framebuffer renderer 持有面板时显式 `SetActive(0)`，所以现有多 owner 调度不变；standalone 则不再需要知道这个内部 owner 开关。

### 20.20.4 修复：DWT CYCCNT 由 Port 自己建立，不依赖其它模块副作用

静态审计确认 `lvgl_port.c` 的 DMA2D timeout、Direct/Ultra 诊断和 handler/bridge 周期统计大量依赖 `DWT->CYCCNT`。旧完整 App 最终会由 `app_perf_init()` 或 Camera SCCB 打开 DWT，所以真机主工程通常看不出问题；但 standalone LCD+LVGL 可能根本没有任何模块启用 CYCCNT。

这不仅会让周期统计失真；更重要的是 DWT-based DMA2D timeout 若在 CYCCNT 不递增时进入等待，失去真正的超时边界。

R5 新增 Port-owned DWT gate：

- `LVGL_Port_Init()` 在进入 LVGL/DMA2D 路径前显式使能 `CoreDebug.TRCENA + DWT.CYCCNTENA`；
- 若 CYCCNT 无法建立，返回 `LVGL_PORT_INIT_DWT_UNAVAILABLE=13`；
- Production health 新增 `LVGL_PORT_PROD_FAIL_DWT_CYCCNT`；
- `LVGL_PortProductionStatus.dwt_cycle_counter` 与 `status` 串口输出直接报告 read-back truth；
- 若 DWT 已经由其它模块运行，Port **不会清零**正在使用的 CYCCNT，只确认它继续运行。

因此以后抽取 LVGL 不再需要了解 Camera/App 的初始化副作用。

### 20.20.5 修复：Demo/benchmark/App 不接受“半初始化 LVGL”

旧代码只要 `LVGL_Port_IsInitialized()==1`，Demo 就可能继续创建对象；而 App 自动轮播/`next`/`page N` 也能进入 LVGL 页。若 core/display 已建立但 Production health 失败，`app_display_service()` 又不会真正推进 LVGL，用户可能看到“页面切换成功但屏幕空白/停住”的假成功。

R5 收紧边界：

- `LVGL_Demo_Init()` 必须先看到 `LVGL_Port_IsProductionReady()`；
- benchmark/profile 只能从已知 Production baseline 启动；
- App 把 LVGL 页当作可选 subsystem：Port Production ready + Demo initialized 才可进入；
- 自动轮播、`next/prev/page N`、`lvgl`、`lvgl scene`、benchmark/profile 命令统一拒绝/跳过 unavailable LVGL，并打印 `prod/demo/stage` 诊断；
- 其它 DSP/Camera/LCD 页面不因 LVGL 子系统失败而被拖入空白页。

这属于 fail-safe integration，不改变正常 `ready=1` 时的页面行为。

### 20.20.6 静态审计修复：公开 Rotate90CW 拒绝源/目标重叠

`LCD_FrameBlitWireRGB565()` 已明确拒绝 source 与 framebuffer 重叠，但 `LCD_FrameBlitWireRGB565Rotate90CW()` 旧实现没有同样保护。分块 transpose 会在后续仍需读取 source 时提前写 destination；若未来调用者错误地传入重叠区，会静默自覆盖。

R5 为 Rotate90CW 增加：

- 源实际 span 的 64-bit 安全计算；
- `uintptr_t` 加法回绕检查；
- 目标整帧范围检查；
- source/destination overlap 直接拒绝；
- 头文件同步声明该 API 不是 in-place rotate。

当前 Camera 使用独立 NC SDRAM 源和 LCD WB framebuffer，正常路径无额外行为变化。

### 20.20.7 本轮全项目静态审计结论

本轮按当前精简交接包的全部 32 个权威文件检查：启动顺序、MPU/scatter/SDRAM 分区、SPI5/DMA packed feed、LCD one-deep queue/EOT callback、DMA2D owner、UART DMA/ring/recovery、Camera DCMI 双槽生命周期、Fault、DSP/Cube、LVGL Port/Demo/benchmark/App 调度，以及 `.ioc`/Keil 工程引用合同。

确认保持不变且未发现需要重写的问题：

```text
SDRAM 低8MiB WT / 中20MiB WB / 顶4MiB NC
SPI5 TX = DMA1_Stream2, WORD/INC4/FIFO FULL, FTH4, 80 Mbit/s
DCMI = DMA2_Stream7, WORD/INC4/FIFO FULL
LCD 独占 SPI TX owner
Camera 独占 DCMI owner
UART BSP 独占 USART DMA owner
DMA2D 仍按 LVGL render / LCD bridge 分时 owner
R2 detach-animation-before-clean 生命周期修复保持原样
Stage-20 Direct/Ultra/FTH4/15ms/wire pipeline 算法保持原样
```

交接 ZIP 缺少大部分 CubeMX generated Core/Drivers/RTE/LVGL 源码仍是**设计行为**，不是本轮发现的缺文件 bug；恢复流程继续严格按本文“CubeMX/Keil/Pack 生成 -> 覆盖权威工程文件”执行。

### 20.20.8 R5 验证边界

R5 没有改性能算法，因此**已真机验证基线仍是 R2**，不能把本轮静态修复写成已上板通过。接手人先完成：

```text
1. 按本文恢复完整 generated/Pack 源码
2. Keil ArmClang V6.24 Rebuild All
3. 上电串口确认：
   LVGL init stage=1
   LVGL PROD ready=1
   health=0x00000000
   portHealth=0x00000000
   generic ... feed/dwt=.../1/1
4. status
5. lvgl scene 8
6. status
```

scene 8 仍应保持 146 objects / 363 animations、Direct/Ultra ready、fallback=0。无需因为 R5 重跑 30/60/120 s 长 benchmark；如果 Rebuild 或短门禁失败，先修 compile/API/read-back 问题，不开启 Stage-21。

## 20.21 Stage-20 Production Zero-Config Integration Candidate R6（2026-08-29）

### 20.21.1 目标：接手人只初始化 LCD + LVGL，就自动吃到通用优化

项目所有者进一步明确接手体验目标：**后续接手人不应理解 Stage-1~20、FTH4、packed DMA、wire pipeline、DMA2D owner、cache/SDRAM ownership 才能写一个普通 LVGL 页面。**

R6 将普通 standalone 集成合同固定为：

```c
LCD_Init();
if (!LVGL_Port_Init()) {
    Error_Handler();
}

/* 此后页面只写标准 LVGL 9.5 API。 */

for (;;) {
    LVGL_Port_Service();
}
```

只要 `LVGL_Port_Init()` 返回 1，就自动成立：

```text
stock LVGL DMA2D policy
+ FULL animation invalidation batching
+ 15 ms animation/display cadence
+ lv_timer_handler deadline gate
+ WT full-screen LVGL draw buffers
+ DMA2D RGB565 -> ST7789 wire bridge
+ WB dual wire framebuffer one-deep pipeline
+ SPI EOT bounded chaining
+ SPI5 80 Mbit/s + FTH4 + 4x packed DMA feed
+ Port-owned DWT timeout/statistics base
```

普通业务代码不得再出现“先打开某个 Stage flag 才有性能”的第二配置流程。Stress scene 8 的 Direct-RGB565 / exact-363 Ultra 仍然是固定 workload 专项，**不透明泛化到任意业务页面**。

### 20.21.2 公开 runtime 收敛为一个 `LVGL_Port_Service()`

R5 standalone 仍要求调用者记住：

```text
LCD_Service()
LVGL_Port_Service()
```

虽然这在 correctness 上成立，但它把内部 cooperative owner 顺序泄漏给了 LVGL 接手人。R6 改为：

```text
LVGL_Port_Service()
    -> LCD_Service()
    -> pending flush submit
    -> active/deadline gate
    -> lv_timer_handler()
```

因此纯 LCD+LVGL 集成只需要一个高频 runtime pump。**不要同时再显式调用 `LCD_Service()`；不要直接调用 `lv_timer_handler()`。** 后者会绕过 Port 的 pending-flush、DMA2D window、deadline gate 与统计/health 合同。

这不是把 LVGL 放进 SysTick/IRQ。裸机 LVGL/DMA 状态机仍保持 cooperative main-loop owner；R6 只是把两个必须按顺序执行的 service 收敛成一个公开入口，所以不会引入 ISR 内渲染、分配、cache 或 HAL re-init 风险。

### 20.21.3 完整 App 不改变已验证 service 顺序

R3 当时拒绝直接把 `LCD_Service()` 隐藏进 `LVGL_Port_Service()`，核心理由是：完整 App 已有真机验证的 cooperative 顺序，如果 public Service 在 App 内再调用一次 LCD，就会形成 double-service 或顺序漂移。R6 不推翻这个 correctness 理由，而是把 public standalone 与 internal multi-renderer 两条入口分开：

```text
public LVGL_Port_Service()
    = LCD_Service() + LVGL core service

internal LVGL_Port_ServiceAfterLCD()
    = LVGL core service only
```

完整 App 继续保持：

```text
LCD_Service
-> BSP_UART_Service
-> OV2640_Service
-> LVGL_Port_SetActive
-> LVGL_Demo_Service
-> LVGL_Port_ServiceAfterLCD
-> LVGL_Benchmark_Service
```

所以 Stage-20 已验证的 App service 顺序和 LCD 调用密度不因 R6 改变；`AfterLCD` 只在定义 `LVGL_PORT_INTERNAL_DIAGNOSTICS` 的内部实现可见，普通业务页面不应知道它存在。

### 20.21.4 R6 接手人注意事项——最终接口边界

普通页面：

```c
#include "lvgl.h"
```

直接使用 `lv_obj_* / lv_label_* / lv_button_* / lv_style_* / lv_anim_* / lv_timer_*`。页面中不要 include `lcd.h`、不要调用 SPI/DMA2D/cache API、不要调用 Stage tuning。

系统集成文件只需知道：

```c
LCD_Init();
LVGL_Port_Init();
LVGL_Port_Service();
```

`LVGL_Port_Init()` 成功即表示通用 Production defaults + runtime read-back health 已闭环；不再存在“Init 成功后再手工开优化”的正常模式。

R6 同时把 `LVGL_Port_SetActive()/IsActive()` 收进 `LVGL_PORT_INTERNAL_DIAGNOSTICS`，并把 `LCD_SetFastSpiChainEnabled()/IsFastSpiChainEnabled()/FastSpiStats` 收进 `LCD_INTERNAL_DIAGNOSTICS`。这不是删除能力，而是让接手人的 IDE 自动补全不再出现“是不是还要手工打开 SPI-FAST/owner”的误导入口；Port/benchmark/App 内部仍可访问。

### 20.21.5 修改边界与验证门禁

R6 **没有修改** SPI5 80M/FTH4/packed DMA、DMA2D bridge、WT/WB/NC、FULL render、15 ms cadence、wire pipeline、Direct/Ultra 算法、R2 lifecycle teardown 或 LCD ISR fast-chain 实现。它只改变 standalone service facade 与 App 内部调用入口。

因此已真机验证基线仍是 R2。R6 最低门禁：

```text
1. ArmClang V6.24 Rebuild All
2. status
3. lvgl scene 8
4. status
```

要求仍为 `LVGL PROD ready=1 / health=0 / portHealth=0`，normal scene 8 保持 146 objects / 363 animations、Direct/Ultra ready、fallback=0。由于完整 App 的 LCD service 顺序未变，不需要为本 DX 改动重新跑 30/60/120 s 长 benchmark。

## 20.22 Production Final Source Release R7（2026-08-29）

### 20.22.1 发布定位：冻结最终源码，不重新开启性能 Stage

项目所有者要求在 R6 zero-config 基础上对**整个当前交接工程**做最终发布审计，而不是只检查 LVGL 正常路径。R7 因此按以下发布面重新遍历全部 32 个权威文件：

```text
CubeMX .ioc / Keil uvprojx+uvoptx / scatter / main+FMC
-> MPU / SDRAM / cache / DMA reachability
-> LCD SPI5 + DMA1_Stream2 + DMA2D + one-deep wire pipeline
-> UART USART1 + RX/TX DMA + error recovery
-> Camera DCMI + DMA2_Stream7 + two-slot ownership
-> Fault diagnostics / DSP / Cube demo
-> LVGL Port / Demo / Benchmark / App scheduler
```

R7 **没有**改变已验证性能主链：SPI5 80 Mbit/s、FTH4、WORD/WORD packed DMA、FIFO FULL、INC4/SINGLE、WT/WB/NC SDRAM、FULL double draw buffer、DMA2D wire bridge、15 ms cadence、Direct/Ultra、R2 detach-animation-before-clean 均保持原合同。此版本只接受能够证明的 correctness/API/文档修复，不做“为了最终版而重构”。

### 20.22.2 修复：SPI-FAST one-deep wire pipeline 的 orphan queue 竞态

这是本轮最重要的显示链 correctness 修复。R6 `LCD_TryQueueRGB565FrameDma2D()` 在 DMA2D bridge 完成后曾采用两步判断：

```text
先看 s_dma_busy
-> 若 busy，再进入临界区发布 queued frame
```

但 Production 默认启用 SPI-FAST，最终 SPI EOT callback 可以直接释放 active transaction。存在一个很窄但真实的窗口：

```text
main: DMA2D 已把下一帧转换到 free wire framebuffer
main: 看到 s_dma_busy=1
IRQ : 最后一个 SPI EOT 到达，释放 active；此时 queue 仍为空，因此 ISR 无 handoff
main: 随后才发布 queued=1
结果: 总线已经 idle，未来也没有 active frame 的完成 IRQ 再消费这条 queue
      -> LCD_IsWirePipelineQueued() 可永久保持1
      -> LVGL 不再提交新帧，表现为偶发永久卡帧
```

R7 将“当前是否 idle”与“是否发布 queue”的决策放进**同一个极短 PRIMASK 临界区**：若 ISR 已经在窗口内把总线释放，则本帧直接走正常 start；若 active 仍在，则在 IRQ 被屏蔽时发布 queue，使随后 EOT 必然能看到它。

同时 `LCD_Service()` 增加防御性自愈不变量：健康路径应始终满足 `idle => no queued frame`；若未来异常路径留下 `idle + queued`，主循环主动尝试启动该 queued frame，而不是永久卡住。健康正常路径不触发这个分支，不改变 Stage-20 时序。

### 20.22.3 修复：USART1 高优先级 error IRQ 可抢占 TX DMA completion 导致双退休

`.ioc` 的真实 IRQ 优先级为：

```text
USART1_IRQn          priority 0
DMA1_Stream0 RX      priority 0
DMA1_Stream1 TX      priority 2
DMA1_Stream2 SPI5 TX priority 3
DCMI/DMA2_Stream7    priority 1
```

旧 `uart_on_tx_complete()` 会先推进 `s_tx.tail`，随后才清 `s_tx_dma_length/s_tx_busy`。由于 USART1 error IRQ 优先级 0 可以抢占 TX DMA complete priority 2，如果 error callback 正好插在这几条赋值之间，就可能把**同一个 in-flight TX chunk 再退休/丢弃一次**，破坏环形缓冲的 `head-tail` 计数并污染后续发送。

R7 把 TX completion 的 ownership retirement 收成一个极短原子提交：

```text
验证 busy/length
-> 保存 completed length
-> tail / completed counters 退休一次
-> clear length / busy
-> reset retry state
-> DMB
```

整个提交期间只屏蔽中断，不做 memcpy、HAL start/abort、打印或阻塞操作。若 completion 先提交，随后 error 看到 no in-flight；若 error 先退休，随后陈旧 completion 会因为 busy/length 已清零而安全忽略，因此同一 chunk 最多退休一次。

### 20.22.4 修复：`OV2640_Init()` 重入时先停止旧 DCMI/DMA

旧 `OV2640_Init()` 是公开 API，但重复调用时会先把 `s_dma_running` 等软件状态清零，而没有保证旧 DCMI/DMA 已经真正停机。若调用者在 streaming/busy 状态下重新初始化传感器，可能出现：

```text
软件认为 capture 已停止
但 DCMI/DMA 仍继续写顶部 NC SDRAM
同时 SCCB 正在 reset/重配 OV2640
```

这会丢失硬件 ownership，也会让随后 slot/descriptor 状态与真实 DMA writer 脱节。R7 在重建软件状态前先检查 `s_dma_running + HAL_DCMI state + DMA state`；只要旧 capture 仍 active/busy，就走既有 `ov2640_normalize_capture_hw()` 安全停止 DCMI/DMA、关 DCMI IRQ/flags，再重建 runtime state。首次上电 HAL READY 路径没有额外动作。

同时补充公开 frame API 文档：`OV2640_TryAcquireFrame()` 返回的是驱动内部可复用 descriptor，当前合同是**单消费者借用模型**，获取后应先 Validate/Release 再获取下一帧；不要长期同时持有多个内部 frame pointer。

### 20.22.5 修复：公开 `LVGL_Port_IsInitialized()` 不再暴露 sticky half-init 假阳性

LVGL 一旦执行过 `lv_init()`，后续失败不能安全地直接重复 `lv_init()`，因此 Port 内部必须保留 `s_initialized` 作为 sticky 状态机事实。R5 已经保证 `LVGL_Port_Init()` 只有在 Production defaults + runtime health 全部成立时才返回1，但 R6 的公开 `LVGL_Port_IsInitialized()` 仍直接返回内部 `s_initialized`。

这意味着极端失败情况下可能出现：

```text
LVGL_Port_Init() == 0
LVGL_Port_IsInitialized() == 1   // 对业务接手人是错误语义
```

R7 将公开语义收敛为：

```c
s_initialized && s_init_status == LVGL_PORT_INIT_OK
```

内部 sticky core/display 状态仍保留，用于防止重复 `lv_init()`；`LVGL_PortProductionStatus.initialized` 文档也明确说明它是内部 core/display 构造事实，不等同于公开“完整 Production Init 成功”。

### 20.22.6 C 语言回卷安全加固：LVGL deadline gate 不再依赖 unsigned->signed 转换

旧 deadline gate 使用：

```c
(int32_t)(now - deadline) < 0
```

在目标 ArmClang 上行为符合预期，但超出 `INT32_MAX` 的 `uint32_t` 转 `int32_t` 属于实现定义转换，不适合作为最终源码的可移植合同。R7 改成与 LCD/UART/Camera 已使用的相同无符号半空间判断：

```c
(uint32_t)(now - deadline) >= 0x80000000UL
```

所有 deadline/退避窗口都远小于 `2^31 ms`，因此跨 `HAL_GetTick()` 回卷时语义等价且完全由无符号模运算定义。

### 20.22.7 发布审计确认保持一致的硬件/内存事实

R7 对 `.ioc`、`main.c`、scatter 与 BSP runtime read-back 再次逐项对照，当前事实为：

```text
Cortex-M7         480 MHz
HCLK/AXI          240 MHz
FMC kernel        280 MHz
SDRAM SDCLK       140 MHz (period/2)
SPI45 kernel      160 MHz from PLL3
SPI5              prescaler /2 = 80 Mbit/s
SPI5 TX DMA       DMA1_Stream2, WORD->WORD, FIFO FULL, MBurst INC4, PBurst SINGLE, FTH4
DCMI DMA          DMA2_Stream7, WORD->WORD, circular, FIFO FULL, MBurst INC4, PBurst SINGLE
UART1 RX/TX DMA   DMA1_Stream0 circular byte / DMA1_Stream1 normal byte
```

MPU/scatter 仍为：

```text
0xC0000000..0xC07FFFFF  8 MiB WT  : LVGL draw/layer/allocator
0xC0800000..0xC1BFFFFF 20 MiB WB  : LCD framebuffer / asset / capacity
0xC1C00000..0xC1FFFFFF  4 MiB NC  : Camera/UART DMA shared
0x38000000..0x3800FFFF 64 KiB NC  : SRAM4 / BDMA
```

`main()` 初始化顺序仍为 MPU/cache -> HAL/clock -> GPIO/DMA/DMA2D/SPI/FMC/UART/DCMI -> App；外部 SDRAM 段仍是 UNINIT，没有发现依赖 C runtime 在 FMC 初始化前清零 SDRAM 的对象。

### 20.22.8 最终静态发布门禁结果

R7 source-freeze 前重新执行的机器/人工门禁：

```text
authoritative file count                 32
C/H lexical delimiter/comment/string     PASS
C/H #if/#endif balance                   PASS
Markdown code-fence balance              PASS
Keil .uvprojx/.uvoptx XML parse           PASS
UTF-8 / NUL / merge-marker               PASS
git diff --check                         PASS
TODO/FIXME/TBD                           none
SDRAM UNINIT non-zero initializer scan   none
public/internal API visibility           PASS
.ioc clock/DMA/IRQ/MPU contract           PASS
scatter/MPU/bsp_memory contract           PASS
```

另外人工复核并**没有修改**的疑点包括：Fault/FPU extended exception frame 的 core-register 取栈布局是正确的；LCD 64-bit SPI timing stats 已通过临界区做快照/清零；DSP `count-1` 数学路径已有前置边界；Camera slot/CT/NDTR 与 UART RX ring 的 SPSC ownership 未发现新的确定性错误。

基于当前 32 个权威文件的静态审计，**没有剩余已知、可确定复现的源码 bug**。这句话只表示当前源码静态审计结论，不等价于“没有任何未来硬件/时序 bug 的数学证明”。

### 20.22.9 R7 最终板级发布门禁

R7 可以作为**最终源码发布包**冻结；但板级 Production 签字必须在目标 STM32H743XIH + Keil ArmClang V6.24 上完成以下最小门禁：

```text
1. 按本文恢复完整 CubeMX generated / Drivers / RTE / LVGL 9.5 Pack 源码
2. Keil ArmClang V6.24 -> Rebuild All
   - 0 error
   - 不接受本次修改新增 warning
3. 上电后：status
   期望：LVGL init=1, stage=1, PROD ready=1,
         health=0x00000000, portHealth=0x00000000,
         feed/dwt=1/1, LCD HAL/DMA error=0
4. lvgl scene 8
   - normal workload 146 objects / 363 animations
   - Direct ready / Ultra ready
   - fallback=0
   - 观察 10~15 分钟，不应出现永久卡帧；再次 status 的 LVGL/LCD/SPI/DMA2D health 仍为0
5. Camera 做一次短 smoke：进入/退出/再次进入 Camera 页面，确认持续出帧、无 DCMI/DMA error
6. LVGL 动画运行期间连续执行多次 status/help 等 UART 命令，确认 TX/RX 继续推进、UART error/dropped 计数无异常增长
```

本轮没有改变像素带宽/算法性能，因此**不要求重跑 `release 30/35/60` 或 120 s benchmark**。10～15 分钟 scene 8 是针对本轮 SPI-FAST orphan-queue 并发修复的发布稳定性观察，不是重新做 Stage 性能探索。

如果以上门禁全部通过，可将本节状态从“source-frozen / 等待板级签字”升级为 **R7 Production Board-Qualified Final**；升级只记录 Keil 构建与真机结果，不再修改已经冻结的性能主链。


---

## 20.23 Production Chinese Manual Final Source Release R8

### 20.23.1 本轮目标：源码本身就是维护手册

R8 不再追求新的 LVGL FPS，也不重新打开 Stage 性能探索。项目所有者要求后续接手人能够**直接阅读源码就知道每一层在做什么、谁拥有资源、什么时候能读写、失败后怎么恢复**。因此本轮把当前 32 文件精简交接包中的人工维护 C/H 逐文件重新注释，并执行“注释真实性 + 执行代码正确性”双审计。

注释标准：

- 模块文件头解释架构、数据流、状态机和禁止事项；
- 公开头文件尽量做到只看 `.h` 即可正确调用，不必跳进 `.c` 猜语义；
- 所有带参数的头文件函数声明都有对应 `@param`，所有非 `void` 接口都有 `@return`；
- 源码中的函数说明覆盖用途、调用上下文、所有权、失败/回退路径和关键不变量；
- 结构体字段逐字段解释；模块静态状态解释 owner、单位、生命周期或发布时机；关键局部变量解释计算角色和单位；
- 解释性文字统一中文。真实 C 符号、API、寄存器、枚举、LVGL/DMA2D/MPU/SPI 等技术名保持原拼写，避免“翻译后搜不到代码”；
- `@brief/@param/@return/@code` 等 Doxygen 指令属于文档工具语法，不翻译；
- `fmc.c` 的 `USER CODE BEGIN/END` 是 CubeMX 机器标记、ST 许可段是官方法律文本，必须原样保留，并已在文件内写中文维护说明解释这一例外；
- 按项目所有者要求 `main.c` 不做本轮人工注释改写；当前精简交接包没有 `fmc.h`。

注释工作本身设置了硬门禁：每批修改后都剥离 C/C++ 注释与空白再和 R7 对比，防止“补注释时顺手改了代码”。最终结果是：

```text
C/H files                              27
main.c                                 byte-for-byte identical to R7
execution-content diffs vs R7          1
intentional execution diff             BSP/Camera/dcmi_ov2640.c only
all other C/H execution content        identical to R7 after comment stripping
```

### 20.23.2 R8 新发现并修复的 Camera 帧所有权窄窗口

R7 已经用 `slot state + sequence + current DMA writer` 防止 CPU 在 DMA 正在覆盖某槽时提交撕裂帧，但 R8 在重新逐路径审计时发现 H7 DCMI DBM 还有一个更窄的时序：

```text
CPU 已借用 slot A 并开始复制
        ↓
DMA 追上 slot A，完整覆盖 A
        ↓
DMA 硬件已经切到 slot B
        ↓
DCMI Frame IRQ 仍未运行，软件 sequence/state 暂时还是旧值
        ↓
旧判断：current writer=B + sequence 未变 -> 可能把 A 误判为仍有效
```

根因是**硬件 DMA 目标切换与软件帧发布不是同一个原子事件**。PRIMASK 只能暂停 CPU IRQ，不能暂停 DMA；因此单纯“关中断 + 看当前 CT”仍不足以证明“从获取到复制完成期间 DMA 从未经过借用槽”。

R8 新增：

- `s_acquire_dma_cursor[2]`：每个已借用槽在获取瞬间的双帧环 DMA 写游标；
- `s_acquire_cursor_valid[2]`：该游标是否仍属于当前借用代次；
- `ov2640_hw_ring_cursor()`：单路循环由 NDTR 映射双帧环；DBM 由 `CT + NDTR` 组合，并用 `CT -> NDTR -> CT` 稳定采样避免跨目标切换拼出假状态；
- `ov2640_dma_cursor_reached_slot()`：比较获取游标到当前游标的前向环距离，只要路径到达借用槽起点就判旧帧失效；
- Stop/Error/Restart/producer-reconcile/Release 全部同步让旧游标代次失效。

这个判定的两槽环数学已做离散穷举：在前进少于一个完整双帧环的所有起点/终点组合中，**未进入借用槽时 0 误杀，进入借用槽时 0 漏判**。长时间停顿超过整环不依赖该游标单独判断，正常帧回调的 `sequence/state` 已经会让旧句柄失效。

`OV2640_ReleaseFrame()` 的手册也明确写出真实保证：释放不是硬件锁，DMA 仍可在 CPU 临界区前后切槽；下一次 TryAcquire 必须且确实会再次读取 CT/NDTR，把硬件事实重新同步回软件所有权。接手人禁止删除这种二次校验。

### 20.23.3 本轮重新复核但没有修改的执行路径

除上述 Camera 修复外，本轮重新检查了：

- LCD SPI5 DMA：命令/像素物理源跨度、WORD/INC4 对齐、one-deep queue、EOT handoff、错误中止；
- UART：RX 循环 DMA producer 位置、TX stage 生命周期、priority-0 USART error 对 priority-2 TX DMA completion 的 R7 原子退休修复；
- Memory/MPU：WT/WB/NC 范围、Cache line 对齐、DMA1/2 可达区间；
- LVGL Port：Production Init/Service、DWT、deadline、DMA2D owner、wire framebuffer、public/internal API 隔离；
- Demo/Benchmark：R2 animation detach-before-clean、Direct/Ultra 固定合同、诊断状态恢复；
- DSP/Cube/App/Fault：数组边界、数学前置条件、帧缓冲 owner、异常栈/PRIMASK；
- `memcpy/memset/vsnprintf` 及 HAL DMA 启停点；
- ISR 与主循环共享的 `volatile`/邮箱/短临界区。

本轮曾复核但判定**不是 bug**的典型疑点也记录如下：

- `_write()` 对 `BSP_UART_Write()` 返回值的指针推进安全，因为底层合同只返回 `0..length`，不会返回负数；
- Cortex-M7 FPU 扩展异常帧的核心寄存器取栈布局仍然正确；
- LCD 64 位 timing 统计通过临界区快照，未发现 torn read；
- Camera `ReleaseFrame()` 不是 DMA 互斥锁，但 TryAcquire 在消费前重新核对硬件 writer，因此不能把软件 FREE 状态单独当成可消费证据。

基于当前交接包的静态复审，除已修 Camera 窄窗口外，**没有再发现能够确定证明的新执行 bug**。这仍然是静态源码结论，不是对所有未来硬件时序的数学证明。

### 20.23.4 R8 中文注释/结构发布门禁

冻结前执行：

```text
authoritative files                         32
C/H files                                   27
manual-comment C/H files                    26（排除 main.c；交接包无 fmc.h）
Clang raw lexical scan                      PASS (27/27)
source function Doxygen coverage            PASS（独立扫描 0 漏项）
source function @param coverage             PASS（独立扫描 0 漏项）
header prototypes @param/@return            PASS（独立扫描 0 漏项）
variable declaration comment heuristic      PASS（0 个无附近说明的真实声明）
@code example Chinese C identifiers         none
pure-English explanatory comment            none（C/H/scatter；仅 fmc.c 机器标记/许可原文例外）
malformed Doxygen/comment patterns          none
UTF-8 / NUL / merge marker                  PASS
trailing whitespace / git diff --check      PASS
C/H delimiter / preprocessor balance        PASS
Keil uvprojx/uvoptx XML                      PASS
Markdown fenced-code balance                PASS
.ioc / uvprojx / uvoptx vs R7               byte-identical
scatter executable syntax vs R7             identical after comment stripping
main.c                                      byte-identical to R7
comment-stripped C/H execution diff         Camera only
Camera two-slot cursor exhaustive model     PASS, 0 false-positive / 0 false-negative
```

上述源码级门禁已经全部通过。R8 交付包也已按发布流程执行 ZIP CRC 测试、重新解压和 32 个文件逐文件 SHA-256 反向比对，结果为 **32/32 完全一致**；因此当前包可以作为 R8 中文手册级最终源码发布包交付。

### 20.23.5 R8 最小板级签字门禁

R8 没有改变 LVGL/SPI/DMA2D 性能主链，因此不需要重跑历史长 benchmark。目标板只需针对“能否编译 + 原性能基线 + Camera 新修复 + UART 并发”做短发布门禁：

```text
1. Keil ArmClang V6.24 -> Rebuild All
   - 0 error
   - 本轮不接受新增 warning

2. status
   - LVGL PROD ready=1
   - health=0 / portHealth=0
   - feed/dwt=1/1
   - LCD/UART/Camera HAL/DMA error 无异常增长

3. lvgl scene 8
   - 146 objects / 363 animations
   - Direct / Ultra ready
   - fallback=0
   - 短时间观察无卡帧即可；R8 未改 LVGL 性能算法

4. camera
   - 进入摄像头页，持续预览
   - 退出，再次进入，确认 DCMI/DMA 可正常重新建立

5. cam test 32
   - PASS
   - captured/displaySubmit/presented 语义正常
   - consumer_late/dropped/error 不出现异常持续增长

6. 摄像头与 LVGL 运行期间连续输入 status/help 等 UART 命令
   - RX/TX DMA 持续推进
   - 无 UART error/dropped 异常增长
```

全部通过后，可把 **R8 Production Chinese Manual Final Source Release** 升级记录为 **R8 Production Board-Qualified Final**；只记录真机签字结果，不再修改已经冻结的性能主链。
