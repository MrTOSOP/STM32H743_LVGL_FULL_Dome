#ifndef BSP_CAMERA_DCMI_OV2640_H
#define BSP_CAMERA_DCMI_OV2640_H

/**
 * @file dcmi_ov2640.h
 * @brief OV2640 + STM32H743 DCMI 连续采集 BSP（LCD 尺寸自动适配版）。
 *
 * ## 自动尺寸模型
 *
 * 摄像头 BSP 不再把 240x240 写死到 DMA 架构里。传给 OV2640_Init() 的采集宽度/高度
 * 由应用层根据 LCD_WIDTH/LCD_HEIGHT 自动推导：
 * - LCD 240x240：DCMI 中心裁剪 240x240，使用单数据流循环的 HT/帧双帧环；
 * - LCD 240x320：采完整 320x240，再由应用层旋转90度铺满 240x320；
 * - LCD 逻辑 320x240：直接采完整 320x240，不旋转。
 *
 * ## DMA 长度自动分流
 *
 * STM32H7 DMA 数据流的单 NDTR 是16bit，但 HAL_DCMI_Start_DMA() 对长度>65535 有官方
 * 多路缓冲区路径：它把总长度不断二分到 <=65535，并调用 HAL_DMAEx_MultiBufferStart_IT()。
 * 本 BSP 利用这一点，让两帧总长度自动选择：
 * - 2*frame_words <= 65535：单路循环，HT=槽0，HAL-门控帧=槽1；
 * - 2*frame_words > 65535：HAL DCMI 双路缓冲区，每个内存目标正好一帧，帧回调
 *   读取 DMA CT 位判断哪一块刚完成。
 *
 * 两种策略都保持 DCMI_MODE_CONTINUOUS，正常每帧不停止/开始；ISR 只发布所有权/计数。
 * 应用层复制完成后再次调用 OV2640_FrameIsValid()；该校验同时检查软件序号、当前硬件写槽和获取前后的
 * DMA 双帧环写游标，因此即使帧 IRQ 尚未来得及发布新序号，只要 DMA 已经进入过借用槽也会丢弃本帧，
 * 不把撕裂/混帧画面提交给 LCD。
 */

#include "dcmi.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @name 摄像头 BSP 统一状态码
 * @{ */
#define OV2640_STATUS_OK       0
#define OV2640_STATUS_ERROR   -1

/** @} */

/** @name 当前驱动支持的传感器/输出上限与双槽 DMA 几何
 * @details 这些宏不仅用于界面，也参与静态缓冲区大小和 HAL DMA 长度计算；修改传感器配置档时必须一起复核。
 * @{ */
#define OV2640_SENSOR_WIDTH        320U
#define OV2640_SENSOR_HEIGHT       240U
#define OV2640_BUFFER_COUNT          2U
#define OV2640_BYTES_PER_PIXEL       2U
#define OV2640_MAX_FRAME_BYTES      (OV2640_SENSOR_WIDTH * OV2640_SENSOR_HEIGHT * OV2640_BYTES_PER_PIXEL)
#define OV2640_MAX_FRAME_WORDS      (OV2640_MAX_FRAME_BYTES / 4U)

/** @} */

/**
 * @brief OV2640 DSP 内建颜色效果枚举。
 * @details 这些效果只改变传感器DSP 的像素处理，不改变 RGB565 数据宽度、摄像头帧字节数或 DCMI/DMA 布局。
 */
typedef enum {
    OV2640_EFFECT_NORMAL = 0,     /**< 正常彩色输出。 */
    OV2640_EFFECT_NEGATIVE,       /**< 彩色负片。 */
    OV2640_EFFECT_BW,             /**< 黑白/灰度风格效果。 */
    OV2640_EFFECT_BW_NEGATIVE     /**< 黑白负片。 */
} OV2640_Effect;

/**
 * @brief 应用层获取到的一帧只读所有权描述。
 * @details
 * `data` 指向驱动内部 NC SDRAM 槽位，不是调用者拥有的永久存储。`sequence` 是获取时绑定的帧代号，
 * 用于在 DMA 生产者追上消费者时识别“这个槽位地址相同，但内容已经不是原来那一帧”。
 */
typedef struct {
    const void *data;       /**< RGB565 原始帧首地址；只读，按宽度*高度*2字节解释。 */
    uint32_t bytes;         /**< 本帧有效字节数，等于宽度*高度*2。 */
    uint16_t width;         /**< DCMI 裁剪后帧宽。 */
    uint16_t height;        /**< DCMI 裁剪后帧高。 */
    uint32_t sequence;      /**< 单调递增帧序号；允许 uint32_t 自然回卷。 */
    uint8_t slot;           /**< 内部双槽索引，当前只能为0/1。 */
} OV2640_Frame;

/**
 * @brief 摄像头运行期诊断快照。
 * @details 用于状态页/UART/上电调试；字段跨 ISR 与主循环更新，不应把整个结构当作严格原子时刻快照。
 */
typedef struct {
    uint32_t frames;               /**< DMA HT / HAL-门控帧发布的真实完整采集帧数。 */
    uint32_t fps_x10;              /**< 最近统计窗口内真实采集 FPS×10，例如 297 表示29.7 FPS。 */
    uint32_t errors;               /**< 错误回调与进展超时累计总数。 */
    uint32_t start_fail;           /**< HAL_DCMI_Start_DMA/前置配置启动失败次数。 */
    uint32_t restarts;             /**< 为恢复异常状态执行硬件归一化/重启的次数。 */
    uint32_t dropped_ready;        /**< 应用层来不及消费而主动丢弃/被 DMA 覆盖的旧就绪帧。 */
    uint32_t consumer_late;        /**< DMA 已追上就绪/ACQUIRED槽位的次数；稳定实时预览的理想值为0。 */
    uint32_t backpressure;         /**< 兼容旧状态字段；连续生产者不等待消费者，正常应保持0。 */
    uint32_t timeouts;             /**< 连续DMA 超过看门狗窗口没有完整帧进度的恢复次数。 */
    uint32_t last_error;           /**< 最近一次摄像头/HAL 错误码；超时会带软件标志位。 */
    uint32_t capture_age_ms;       /**< 距最近完整帧边界的毫秒数；首帧到达前为距 DMA 启动看门狗 epoch 的时间；capture_active=0 时返回0。 */
    uint16_t sensor_id;            /**< 启动时读取的 PIDH/PIDL 组合值。 */
    uint16_t width;                /**< 当前 DCMI 裁剪输出宽。 */
    uint16_t height;               /**< 当前 DCMI 裁剪输出高。 */
    uint8_t initialized;           /**< OV2640_Init() 是否成功完成。 */
    uint8_t streaming;             /**< 上层是否保持“持续采集”请求。 */
    uint8_t capture_active;        /**< DMA/DCMI 当前是否真的在运行；错误退避期间可为0。 */
    uint8_t ready_count;           /**< 采样时刻两槽中就绪的数量。 */
    uint8_t dma_strategy;          /**< 0=单路循环 HT/帧；1=HAL DCMI 双路缓冲区。 */
    uint8_t dcmi_state;            /**< HAL_DCMI_GetState() 的低8位快照。 */
    uint8_t dma_state;             /**< HAL_DMA_GetState() 的低8位快照；无 DMA 句柄时为0xFF。 */
} OV2640_Stats;

/**
 * @brief 配置传感器、RGB565 配置档、DCMI 裁剪和双槽描述符；不自动开始连续采集。
 * @param width 最终采集宽度，必须 1..320 且 4 像素对齐。
 * @param height 最终采集高度，必须 1..240 且 4 像素对齐。
 * @return `OV2640_STATUS_OK` 或 `OV2640_STATUS_ERROR`。
 * @pre CubeMX 已完成 GPIO/DCMI/DMA/FMC 初始化，SCCB 线有正确开漏/上拉。
 * @post 成功后可调用 OV2640_StartStreaming()；失败时 IsInitialized()==0。
 */
int8_t OV2640_Init(uint16_t width, uint16_t height);
/**
 * @brief 请求连续采集并启动 DCMI/DMA 两帧环。
 * @return OK=硬件已在运行或本次启动成功；错误=未初始化、启动失败，或仅保留采集请求但 DMA 尚未恢复。
 * @note 启动失败时连续采集请求仍会保留，OV2640_Service() 负责指数退避恢复。
 */
int8_t OV2640_StartStreaming(void);
/**
 * @brief 停止自动恢复请求并安全收尾 DCMI/DMA，释放全部摄像头槽位所有权。
 * @warning 调用后此前获取的 `OV2640_Frame*` 一律视为失效，不能继续提交/读取。
 */
void OV2640_StopStreaming(void);
/**
 * @brief 推进摄像头错误恢复、进展看门狗、FPS 统计和延时重启。
 * @details 应在主超级循环高频调用；正常帧生产者在 IRQ 中自动推进，不需要每帧调用 HAL 开始/停止。
 */
void OV2640_Service(void);

/**
 * @brief 非阻塞获取当前最新且硬件确认未在覆盖的完整帧。
 * @return 驱动内部只读描述符；无安全就绪帧返回 NULL。
 * @details 若两帧都就绪，会优先取更新帧并丢弃旧帧，以实时性优先而不是积压播放。
 * @warning 当前 API 是单消费者借用模型：每次获取后必须先 `FrameIsValid()`/`ReleaseFrame()`，再调用下一次 TryAcquire；
 *          返回的是驱动内部可复用描述符，不支持同时长期持有多个帧 pointer。
 */
const OV2640_Frame *OV2640_TryAcquireFrame(void);
/**
 * @brief 在应用层完成整帧复制后再次确认该序号和对应像素尚未被循环 DMA 覆盖。
 * @param frame 必须是 TryAcquire 返回的内部描述符。
 * @return 1=复制结果仍对应单一完整帧；0=应丢弃刚复制出的目标帧缓冲。
 * @details 除软件状态/序号外，还利用 DMA 硬件写槽和获取前后的环形写游标封住帧 IRQ 延迟窗口。
 * @note 关闭 CPU 中断不能暂停 DMA，所以实时预览正确性依赖这次二次校验。
 */
uint8_t OV2640_FrameIsValid(const OV2640_Frame *frame);
/**
 * @brief 归还通过 TryAcquire 获取的当前软件代次；下一次获取仍会重新核对 DMA 硬件写入者。
 * @param frame TryAcquire 返回的描述符；NULL/伪造/过期描述符会安全忽略。
 * @details 若生产者回调已经把该槽改成采集中，本函数不会再改回空闲；但 DMA 本身不受 PRIMASK 暂停，
 *          因此“释放瞬间的软件状态”不是硬件互斥锁。真正的消费安全性由下一次 `OV2640_TryAcquireFrame()`
 *          在选择就绪帧前重新读取 CT/NDTR 并校正当前写槽来保证。
 */
void OV2640_ReleaseFrame(const OV2640_Frame *frame);

/**
 * @brief 复制当前摄像头诊断统计。
 * @param stats 输出结构；NULL 时不做任何操作。
 */
void OV2640_GetStats(OV2640_Stats *stats);
/**
 * @brief 查询上一次 OV2640_Init() 是否成功完成。
 * @return 1=已配置；0=未初始化/初始化失败。
 */
uint8_t OV2640_IsInitialized(void);
/**
 * @brief 查询上层连续采集请求是否为真。
 * @return 1=希望持续采集；0=已停止。
 * @note 不等价于 DMA 当前一定活动；恢复退避期间连续采集可为1而 capture_active 为0。
 */
uint8_t OV2640_IsStreaming(void);
/**
 * @brief 读取 PIDH/PIDL 组合传感器 ID。
 * @return 常见 0x2640/0x2642；SCCB 失败返回0。
 */
uint16_t OV2640_ReadID(void);

/**
 * @brief 开关 OV2640 水平镜像。
 * @param enable 非零表示开启水平镜像，零表示关闭；函数内部会归一化为布尔状态并更新对应传感器寄存器位。
 * @return OV2640_STATUS_OK 表示寄存器事务完成；OV2640_STATUS_ERROR 表示未初始化、参数/通信或寄存器写入失败。
 */
int8_t OV2640_SetHorizontalMirror(uint8_t enable);
/**
 * @brief 开关 OV2640 垂直翻转。
 * @param enable 非零表示开启垂直翻转，零表示关闭；只改变传感器输出方向，不修改 LCD 逻辑方向配置。
 * @return OV2640_STATUS_OK 表示成功；OV2640_STATUS_ERROR 表示操作失败。
 */
int8_t OV2640_SetVerticalFlip(uint8_t enable);
/**
 * @brief 设置 OV2640 DSP 饱和度离散档位。
 * @param level 饱和度等级，合法范围 -2..+2；0 为中性基线，绝对值越大表示调整幅度越大。
 * @return OV2640_STATUS_OK 表示全部 SCCB 写入成功；否则返回 OV2640_STATUS_ERROR。
 */
int8_t OV2640_SetSaturation(int8_t level);
/**
 * @brief 设置 OV2640 DSP 亮度离散档位。
 * @param level 亮度等级，合法范围 -2..+2；0 为中性基线，超出范围不会写寄存器。
 * @return OV2640_STATUS_OK 表示成功；否则返回 OV2640_STATUS_ERROR。
 */
int8_t OV2640_SetBrightness(int8_t level);
/**
 * @brief 设置 OV2640 DSP 对比度离散档位。
 * @param level 对比度等级，合法范围 -2..+2；内部按同一下标成对写入两组 DSP参数。
 * @return OV2640_STATUS_OK 表示成功；否则返回 OV2640_STATUS_ERROR。
 */
int8_t OV2640_SetContrast(int8_t level);
/**
 * @brief 设置 OV2640 DSP 颜色特效。
 * @param effect 目标 OV2640_Effect 枚举值；仅接受头文件定义的正常、负片、黑白和黑白负片模式。
 * @return OV2640_STATUS_OK 表示成功；未知枚举值或 SCCB 写入失败返回 OV2640_STATUS_ERROR。
 */
int8_t OV2640_SetEffect(OV2640_Effect effect);
/**
 * @brief 开关 OV2640 内建彩条测试图。
 * @param enable 非零表示输出传感器测试彩条，零表示恢复正常图像；用于排查摄像头到 DCMI/LCD 的数据链路。
 * @return OV2640_STATUS_OK 表示成功；否则返回 OV2640_STATUS_ERROR。
 */
int8_t OV2640_SetColorBar(uint8_t enable);

#ifdef __cplusplus
}
#endif

#endif /* BSP_CAMERA_DCMI_OV2640_H：头文件保护结束。 */
