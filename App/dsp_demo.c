/**
 * @file dsp_demo.c
 * @brief CMSIS-DSP 信号处理、抗锯齿波形展示和李萨如 XY 轨迹实现。
 *
 * @details
 * 这里刻意不做任何 LCD DMA 启动。应用层取得可写帧缓冲后调用本模块完成 CPU 绘图，
 * 再由原有 LCD_TryPresentFrameBuffer() 统一执行 D-缓存写回和 SPI5 DMA 所有权交接。
 */

/**
 * @section dsp_c_reading_guide 维护者阅读 dsp_demo.c 的推荐顺序
 * `generate_signal()` 负责基础信号；`render_*_page()` 负责 CMSIS-DSP 示例；最末的三个公开渲染
 * 接口负责页面分派。李萨如是 XY 参数轨迹，不经过普通 `draw_trace(y[t])` 路径。所有静态 float32
 * 工作数组会被不同页面复用，因此本文件默认只有一个主循环渲染者，不能并发调用。
 */

/**
 * @section dsp_demo_design DSP 演示层设计说明
 *
 * 本文件同时承担“合成测试信号”“CMSIS-DSP 算法演示”“屏幕可视化”三件事，但仍保持
 * 与 LCD DMA 解耦：这里拿到的帧必须已经由应用层确认归 CPU 所有，函数返回时只代表
 * 帧缓冲内存绘制结束，并不代表该帧已经显示。
 *
 * 算法统一使用 float32_t，原因是 STM32H743 Cortex-M7 带单精度 FPU，CMSIS-DSP 对 M7
 * 有专门优化，且演示代码的可读性/可验证性比极限省周期更重要。容量型 DSP 工作数组统一放在
 * 可缓存 SDRAM，给片内 SRAM 留出空间；这些数组只由 CPU/CMSIS-DSP 使用，不与 DMA 共享。
 * 这是当前“实时性要求不高”的阶段性容量取舍，不是永久性能合同。未来出现硬实时截止时刻时，
 * 应基于 DWT/缓存/总线实测把热点小工作块迁 DTCM/AXI SRAM、热点内核迁 ITCM，或采用
 * SDRAM 分块/双缓冲流水；不要因为本文件现在用了 MEM_SDRAM_CACHED 就阻止后续性能迁移。
 *
 * 可视化坐标约定：
 *   - 普通信号/DSP 页：横轴是归一化时间/频率频点，纵轴先归一化到 [-1,+1] 再 map_y；
 *   - 李萨如页：X/Y 都是归一化信号，屏幕中心就是坐标原点；
 *   - 抗锯齿只用于连续曲线，网格/文本仍用普通像素，控制 CPU 绘图开销。
 *
 * 动态李萨如的“动态”不改变页面的整数频率比 a:b。每个页面只缓慢调制相位差和小幅度
 * 包络，并增加一个沿轨迹运行的当前采样点，因此既保留物理含义，又能在 LCD 上明显看出
 * 实时变化。时间先对有限周期取模再转浮点，可避免 HAL_GetTick() 长时间运行后 float32
 * 精度逐渐变粗。
 */

#include "dsp_demo.h"

#include "lcd.h"
#include "bsp_memory.h"

#include "arm_math.h"

#include <stdint.h>
#include <string.h>

#define DSP_PI_F                    3.14159265358979323846f
#define DSP_TWO_PI_F                (2.0f * DSP_PI_F)
#define DSP_FFT_SIZE                256U
#define DSP_PROCESS_SAMPLES         256U
#define DSP_AUTOCORR_SAMPLES        96U
#define DSP_AUTOCORR_OUTPUT         (2U * DSP_AUTOCORR_SAMPLES - 1U)
#define DSP_FIR_TAPS                17U
#define DSP_PLOT_TOP                31
#define DSP_PLOT_BOTTOM_MARGIN      22
#define DSP_LISSAJOUS_POINTS        420U
#define DSP_SERVICE_INTERVAL_MASK    0x1FU /* 每32个采样/线段给LCD状态机一次推进机会 */

/*
 * --------------------------- DSP 工作区与状态 -----------------------------
 * s_ready 只表示 CMSIS-DSP 软件实例是否初始化成功，不代表任何硬件状态。
 * s_input/s_output/s_aux 是多个演示页面复用的 256 点工作区，页面渲染是串行的，因此无需
 * 为每个页面单独分配数组。FFT 采用 arm_rfft_fast_f32：`s_fft` 保存时域输入，`s_aux` 接收
 * CMSIS-DSP 打包 RFFT 输出，`s_mag` 保存正频率半谱幅值。FIR/Biquad 状态每次演示按需要清零，
 * 使页面切换后结果可重复。
 */

static uint8_t s_ready; /**< CMSIS-DSP 软件实例是否已完成初始化；1=可渲染 DSP 页面，0=初始化未完成/失败。 */

static arm_rfft_fast_instance_f32 s_rfft; /**< 256 点实数 FFT 实例；`DSP_Demo_Init()` 初始化后由 FFT 页面只读使用。 */

static arm_fir_instance_f32 s_fir; /**< FIR 低通实例；状态缓冲指向 `s_fir_state`，每次对应演示会按需要重新建立/清零。 */

static arm_biquad_casd_df1_inst_f32 s_biquad; /**< 一阶级联数量为 1 的 DF1 Biquad 实例；状态保存在 `s_biquad_state`。 */

/* DSP 数值工作区属于容量型、可重复初始化的数据，统一放可缓存 SDRAM。
 * 这些数组只由 CPU/CMSIS-DSP 使用，不参与 DMA；App_Init() 在 MX_FMC_Init() 之后
 * 才调用 DSP_Demo_Init()，因此 UNINIT SDRAM 不会在 FMC 建立前被访问。 */

static float32_t s_input[DSP_PROCESS_SAMPLES] MEM_SDRAM_CACHED; /**< 多个 DSP 页面复用的主输入工作区，256 个 float32_t，仅由 CPU/CMSIS-DSP 访问。 */

static float32_t s_output[DSP_PROCESS_SAMPLES] MEM_SDRAM_CACHED; /**< DSP 算法主输出工作区；绘图前通常保存滤波/包络等最终结果。 */

static float32_t s_aux[DSP_PROCESS_SAMPLES] MEM_SDRAM_CACHED; /**< 通用辅助工作区；FFT 页面还用来接收 CMSIS-DSP 的打包 RFFT 输出。 */

static float32_t s_fft[DSP_FFT_SIZE] MEM_SDRAM_CACHED; /**< FFT 专用时域输入缓冲；执行 RFFT 前由信号生成函数完整覆盖。 */

static float32_t s_mag[DSP_FFT_SIZE / 2U] MEM_SDRAM_CACHED; /**< RFFT 正频率半谱幅值数组，共 128 个频点。 */

static float32_t s_fir_state[DSP_PROCESS_SAMPLES + DSP_FIR_TAPS - 1U] MEM_SDRAM_CACHED; /**< CMSIS FIR 状态延迟线；长度满足 blockSize+taps-1 合同。 */

static float32_t s_biquad_state[4U] MEM_SDRAM_CACHED; /**< 单级 DF1 Biquad 的 4 个状态量缓冲，按 CMSIS-DSP 约定排列。 */

static float32_t s_corr[DSP_AUTOCORR_OUTPUT] MEM_SDRAM_CACHED; /**< 自相关完整输出工作区，长度为 2*N-1；中心索引对应零延迟。 */

static float32_t s_hann[DSP_FFT_SIZE] MEM_SDRAM_CACHED; /**< 256 点 Hann 窗系数表；初始化后只读复用，减少每帧重复计算。 */

static const float32_t s_fir_coeffs[DSP_FIR_TAPS] = {
    -0.003062003f, -0.005031108f, -0.006772691f,  0.000000000f,
     0.025547699f,  0.073083322f,  0.132472847f,  0.182615819f,
     0.202292231f,
     0.182615819f,  0.132472847f,  0.073083322f,  0.025547699f,
     0.000000000f, -0.006772691f, -0.005031108f, -0.003062003f
};

/* RBJ Butterworth-like 低通：fc≈0.08*Fs，CMSIS DF1 的反馈系数采用 +a1/+a2 形式。 */

static const float32_t s_biquad_coeffs[5] = {
    0.046131802f, 0.092263604f, 0.046131802f, 1.307285028f, -0.491812237f
};

static const char *s_signal_titles[DSP_SIGNAL_COUNT] = {
    "SINE", "SQUARE", "TRIANGLE", "SAWTOOTH", "AM", "FM", "CHIRP",
    "JITTER", "IMPULSE/RING", "PRBS/ISI", "NOISE", "MULTI-TONE", "DAMPED SINE"
};

static const char *s_process_titles[DSP_PROCESS_COUNT] = {
    "FIR LOW-PASS", "BIQUAD LOW-PASS", "RFFT SPECTRUM", "HANN + RFFT",
    "ENVELOPE", "AUTOCORRELATION", "RMS / PEAK"
};

static const char *s_lissajous_titles[DSP_LISSAJOUS_COUNT] = {
    "1:1 PHASE SWEEP", "1:1 DYN ORBIT", "1:2 DYNAMIC", "2:3 DYNAMIC",
    "3:4 DYNAMIC", "3:5 DYNAMIC", "4:5 DYNAMIC"
};

/**
 * @brief 均匀采样正弦的递推状态。
 * @details 对固定相位步长，先计算一次 sin/cos(step)，之后每个样本只做乘加：
 *          sin(a+d)=sin(a)cos(d)+cos(a)sin(d)。这能把大量 arm_sin_f32() 调用
 *          从“每采样点一次”降到“每条振荡器每帧两次”，尤其适合李萨如/多音/FFT输入。
 */
typedef struct {
    float32_t s;  /**< 当前相位的 sin 值；每推进一个采样点原地更新。 */
    float32_t c;  /**< 当前相位的 cos 值；与 `s` 成对维护，避免重复调用三角函数。 */
    float32_t sd; /**< 固定相位步长 `step` 的 sin 值；初始化后保持不变。 */
    float32_t cd; /**< 固定相位步长 `step` 的 cos 值；初始化后保持不变。 */
} DSP_Oscillator;

/**
 * @brief 初始化递推正弦振荡器的当前相位和固定步长 sin/cos。
 * @param osc 输出状态结构；调用者保证非 NULL。
 * @param phase_rad 当前初相位，弧度。
 * @param step_rad 每个采样点的固定相位增量，弧度。
 * @details 只在一条轨迹/信号开始时调用昂贵的 arm_sin_f32/arm_cos_f32，后续逐点通过乘加递推，降低整帧三角函数开销。
 */
static void dsp_osc_init(DSP_Oscillator *osc, float32_t phase_rad, float32_t step_rad)
{
    osc->s = arm_sin_f32(phase_rad);
    osc->c = arm_cos_f32(phase_rad);
    osc->sd = arm_sin_f32(step_rad);
    osc->cd = arm_cos_f32(step_rad);
}

/**
 * @brief 将递推振荡器前进一步，计算 `phase += step` 后的新 sin/cos。
 * @param osc 原地更新的振荡器状态。
 * @details 先保存旧 s/c，避免更新顺序让第二个公式读到“半更新”状态；长序列可能有微小浮点漂移，当前每帧都会重新初始化，因此不会无限累计。
 */
static void dsp_osc_advance(DSP_Oscillator *osc)
{
    /* 局部变量：`s`：递推三角函数计算的局部 sin/cos 中间值，避免更新顺序破坏另一分量。 */
    float32_t s = osc->s;
    /* 局部变量：`c`：递推三角函数计算的局部 sin/cos 中间值，避免更新顺序破坏另一分量。 */
    float32_t c = osc->c;
    osc->s = s * osc->cd + c * osc->sd;
    osc->c = c * osc->cd - s * osc->sd;
}

/** 把系统 Tick 映射到一个严格首尾连续的 0..2pi 周期，避免大浮点时间和人工截断跳变。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 * @param period_ms 一个完整周期的毫秒数；调用者必须保证非零，函数通过整数取模限制浮点相位误差。
 */
static float32_t dsp_period_phase(uint32_t now_ms, uint32_t period_ms)
{
    /* 局部变量：`local`：`now_ms` 在当前周期内的毫秒余数，范围为 `0..period_ms-1`；先做整数取模可避免大时间值直接转浮点造成精度损失。 */
    uint32_t local;
    if (period_ms == 0U) return 0.0f;
    local = now_ms % period_ms;
    return DSP_TWO_PI_F * (float32_t)local / (float32_t)period_ms;
}

/** 返回 0..1 周期相位，供三角/方波等无需三角函数的波形使用。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 * @param period_ms 一个完整周期的毫秒数；调用者必须保证非零，函数通过整数取模限制浮点相位误差。
 */
static float32_t dsp_period_cycles(uint32_t now_ms, uint32_t period_ms)
{
    if (period_ms == 0U) return 0.0f;
    return (float32_t)(now_ms % period_ms) / (float32_t)period_ms;
}

/**
 * @brief DSP 长循环中的协作式 LCD 服务检查点。
 * @param index 当前样本/频点/轨迹点序号；只用低位决定本次是否调用 `LCD_Service()`。
 * @details 不等待 DMA，也不改变 DSP 数学状态；目的只是让短 CASET/RASET/RAMWR 阶段在长计算期间
 *          及时衔接。`DSP_SERVICE_INTERVAL_MASK` 必须保持为 `2^n-1` 形式，才能用位与代替取模。
 */
static void dsp_lcd_service_checkpoint(uint32_t index)
{
    if ((index & DSP_SERVICE_INTERVAL_MASK) == 0U) LCD_Service();
}

/** 生成固定频率、均匀采样的正弦序列；整个数组只需初始化振荡器时的4次快速三角函数。
 * @param dst 输出样本数组，容量至少为 `count` 个 float32_t。
 * @param count 需要生成/处理的 float32_t 样本数。
 * @param amplitude 归一化峰值幅度；演示信号通常使用 0..1，未映射到物理单位。
 * @param cycles_across 整个 `count` 样本窗口内包含的正弦周期数，可为非整数。
 * @param phase_rad 初始相位，单位为弧度；只影响当前生成/渲染结果。
 */
static void dsp_fill_sine(float32_t *dst, uint32_t count, float32_t amplitude,
                          float32_t cycles_across, float32_t phase_rad)
{
    /* 局部变量：`osc`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator osc;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`step`：相邻正弦样本之间的固定相位增量，单位弧度/样本。 */
    float32_t step;
    if (dst == NULL || count == 0U) return;
    step = (count > 1U) ? (DSP_TWO_PI_F * cycles_across / (float32_t)(count - 1U)) : 0.0f;
    dsp_osc_init(&osc, phase_rad, step);
    for (i = 0U; i < count; ++i) {
        dst[i] = amplitude * osc.s;
        dsp_osc_advance(&osc);
        dsp_lcd_service_checkpoint(i);
    }
}

/**
 * @brief 轻量十进制格式化：只处理界面中的小整数，避免动画热路径调用 snprintf/printf。
 * @details 返回更新后的写指针；结束指向最后一个可写字符位置之前，始终为结尾 NUL 留空间。
 * @param dst 目标缓冲区/目标地址；写入范围由其余长度、尺寸或步幅参数限制。
 * @param end 本地字符串缓冲的写入上界；函数始终在该边界前停止。
 * @param value 待转换为十进制文本的无符号整数；函数会逐位取模，不保留原值副本。
 * @param min_digits 最少输出的十进制位数，不足部分在高位补零。
 */
static char *dsp_append_u32(char *dst, char *end, uint32_t value, uint32_t min_digits)
{
    /* 局部变量：`tmp`：用于把无符号整数逐位转换成十进制字符的栈上临时字符数组；最多容纳 10 位 `uint32_t`，随后逆序追加到目标文本。 */
    char tmp[10];
    /* 局部变量：`n`：`tmp[]` 中当前已生成的十进制数字个数，同时作为逆序回写时的栈顶下标；最大为 10。 */
    uint32_t n = 0U;
    if (dst == NULL || end == NULL || dst >= end) return dst;
    do {
        tmp[n++] = (char)('0' + (value % 10U));
        value /= 10U;
    } while (value != 0U && n < sizeof(tmp));
    while (n < min_digits && n < sizeof(tmp)) tmp[n++] = '0';
    while (n != 0U && dst < end) *dst++ = tmp[--n];
    return dst;
}

/**
 * @brief 把一个 NUL 结尾字符串追加到受上界保护的本地文本缓冲区。
 * @param dst 当前写指针。
 * @param end 最后一个允许写入普通字符的位置；函数始终为最终 NUL 预留空间。
 * @param text 待追加的只读字符串；函数不保存该指针。
 * @return 更新后的写指针，便于调用者继续链式追加其它字段。
 */
static char *dsp_append_text(char *dst, char *end, const char *text)
{
    if (dst == NULL || end == NULL || text == NULL) return dst;
    while (*text != '\0' && dst < end) *dst++ = *text++;
    return dst;
}

/**
 * @brief 把一个 32 位有符号整数以十进制文本追加到受边界保护的本地缓冲区。
 * @param dst 当前写指针。
 * @param end 最后一个允许写入普通字符的位置。
 * @param value 待格式化整数；负数先输出负号，再以 64 位中间量安全取得绝对值。
 * @return 更新后的写指针。
 */
static char *dsp_append_i32(char *dst, char *end, int32_t value)
{
    /* 局部变量：`magnitude`：有符号整数绝对值对应的无符号幅值，用于十进制格式化并安全处理负数。 */
    uint32_t magnitude;
    if (value < 0) {
        if (dst < end) *dst++ = '-';
        magnitude = (uint32_t)(-(int64_t)value);
    } else {
        magnitude = (uint32_t)value;
    }
    return dsp_append_u32(dst, end, magnitude, 1U);
}

/**
 * @brief 生成二次相位扫频：phi(u)=2pi(A*u+B*u^2)+phi0。
 * @details 利用“相位一阶差分线性变化、二阶差分恒定”的性质，同时递推信号 phasor 与
 *          step phasor。整帧只在初始化时求有限次 sin/cos，循环内全部是乘加，数学上仍是
 *          与原二次相位公式相同的扫频。

 * @param dst 输出样本数组，容量至少为 `count` 个 float32_t。
 * @param count 需要生成/处理的 float32_t 样本数。
 * @param amplitude 归一化峰值幅度；演示信号通常使用 0..1，未映射到物理单位。
 * @param linear_cycles 扫频相位的一次项系数，表示窗口内的基础线性周期数。
 * @param quadratic_cycles 扫频相位的二次项系数，控制频率随样本位置变化的斜率。
 * @param phase_rad 初始相位，单位为弧度；只影响当前生成/渲染结果。
 */
static void dsp_fill_chirp(float32_t *dst, uint32_t count, float32_t amplitude,
                           float32_t linear_cycles, float32_t quadratic_cycles,
                           float32_t phase_rad)
{
    /* 局部变量：`signal`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator signal;
    /* 局部变量：`step`：扫频的复数相位步进振荡器；其当前角度表示本样本的相位增量，并按 `delta2` 在每个样本后继续旋转。 */
    DSP_Oscillator step;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`n`：相邻首尾样本之间的间隔数量，即 `count - 1` 的浮点形式；用于把扫频系数归一化到整个样本窗口。 */
    float32_t n;
    /* 局部变量：`delta0`：扫频初始相位增量，表示采样起点的瞬时数字角频率。 */
    float32_t delta0;
    /* 局部变量：`delta2`：扫频相位增量的二阶差分，用于逐样本生成线性扫频而避免重复三角函数计算。 */
    float32_t delta2;

    if (dst == NULL || count == 0U) return;
    if (count == 1U) {
        dst[0] = amplitude * arm_sin_f32(phase_rad);
        return;
    }
    n = (float32_t)(count - 1U);
    delta0 = DSP_TWO_PI_F * (linear_cycles / n + quadratic_cycles / (n * n));
    delta2 = DSP_TWO_PI_F * (2.0f * quadratic_cycles / (n * n));
    dsp_osc_init(&signal, phase_rad, 0.0f);
    dsp_osc_init(&step, delta0, delta2);
    for (i = 0U; i < count; ++i) {
        /* 局部变量：`ss`：递推三角函数计算的局部 sin/cos 中间值，避免更新顺序破坏另一分量。 */
        float32_t ss = signal.s;
        /* 局部变量：`sc`：递推三角函数计算的局部 sin/cos 中间值，避免更新顺序破坏另一分量。 */
        float32_t sc = signal.c;
        dst[i] = amplitude * ss;
        /* 复数振荡器状态乘以当前相位步进旋量：数学含义为 `signal *= step`。 */
        signal.s = ss * step.c + sc * step.s;
        signal.c = sc * step.c - ss * step.s;
        /* 相位步进旋量本身再前进一步：数学含义为 `step *= exp(j*delta2)`，从而让瞬时频率按样本线性变化。 */
        dsp_osc_advance(&step);
        dsp_lcd_service_checkpoint(i);
    }
}

/** 单遍求绝对值最大值，避免 arm_abs_f32()+arm_max_f32() 对同一数组做两次完整扫描。
 * @param src 待扫描的 float32_t 样本首地址；只读借用，至少包含 `count` 个元素。
 * @param count 需要生成/处理的 float32_t 样本数。
 */
static float32_t dsp_absmax(const float32_t *src, uint32_t count)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`max_abs`：本轮计算得到的最大值/上界临时量，用于归一化或门限比较。 */
    float32_t max_abs = 0.0f;
    if (src == NULL) return 0.0f;
    for (i = 0U; i < count; ++i) {
        /* 局部变量：`v`：当前正在扫描的浮点样本值；读取后取绝对值并与已有最大值比较。 */
        float32_t v = src[i];
        if (v < 0.0f) v = -v;
        if (v > max_abs) max_abs = v;
    }
    return max_abs;
}

/**
 * @brief 把浮点值限制到闭区间 [lo, hi]。
 * @details 主要用于绘图前归一化，防止噪声/滤波瞬态把坐标映射到过大的屏外整数。
 *          这里不使用 CMSIS 的专用饱和运算接口，是因为输入就是 float32_t 且逻辑十分简单。

 * @param v 待限制/映射的标量输入值。
 * @param lo 允许区间的下界；必须不大于上界。
 * @param hi 允许区间的上界；必须不小于下界。
 */
static float32_t dsp_clampf(float32_t v, float32_t lo, float32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/**
 * @brief 生成确定性的 32位混合值，供 PRBS/伪随机噪声演示使用。
 * @details 这是可重复的整数哈希，而不是密码学随机数。相同索引与 `time_bucket` 必然得到
 *          相同结果，方便页面重绘时保持稳定，不需要维护全局随机数发生器状态。

 * @param value 待混合的 32 位无符号输入；函数原地执行移位异或与乘法雪崩，不解释其物理含义。
 * @return 确定性的 32 位混合结果；相同输入始终得到相同输出。
 */
static uint32_t dsp_hash(uint32_t value)
{
    value ^= value >> 16U;
    value *= 0x7FEB352DUL;
    value ^= value >> 15U;
    value *= 0x846CA68BUL;
    value ^= value >> 16U;
    return value;
}

/**
 * @brief 把整数哈希映射为约 [-1,+1] 的可重复白噪声样本。
 * @param index 样本序号。
 * @param time_bucket 时间分桶；分桶变化时整段噪声更新，而同一桶内重绘保持一致。
 */
static float32_t dsp_noise(uint32_t index, uint32_t time_bucket)
{
    /* 局部变量：`h`：由样本序号和时间分桶混合得到的 32 位确定性哈希值；后续截取其中 16 位映射为白噪声幅值。 */
    uint32_t h = dsp_hash(index * 0x9E3779B9UL + time_bucket * 0x85EBCA6BUL);
    /* 局部变量：`centered`：把哈希伪随机数映射到以 0 为中心的有符号 16 位范围后的整数值。 */
    int32_t centered = (int32_t)((h >> 8U) & 0xFFFFU) - 32768;
    return (float32_t)centered / 32768.0f;
}

/**
 * @brief 生成幅值约 [-1,+1] 的三角波。
 * @param cycles 以“周期”为单位的连续相位，可大于 1。
 * @details 先取小数相位再做分段线性映射，避免依赖查表，因此缩放频率时没有 LUT 台阶。
 */
static float32_t dsp_triangle(float32_t cycles)
{
    /* 局部变量：`whole`：连续相位/周期数的整数部分，用于把周期归一化到 0..1 的小数相位。 */
    int32_t whole = (int32_t)cycles;
    /* 局部变量：`p`：当前连续相位去掉整数周期后的归一化小数相位，范围经修正后为 [0,1)。 */
    float32_t p = cycles - (float32_t)whole;
    /* 局部变量：`d`：三角波到半周期中心的距离/分段中间量，用于构造 -1..1 波形。 */
    float32_t d;
    if (p < 0.0f) p += 1.0f;
    d = p - 0.5f;
    if (d < 0.0f) d = -d;
    return 1.0f - 4.0f * d;
}

/**
 * @brief 生成幅值约 [-1,+1] 的上升锯齿波。
 * @details 只使用相位小数部分；在相位回绕处存在有意的跳变，用于展示非带限波形。

 * @param cycles 当前连续相位，单位为“周期”；仅使用其小数部分生成锯齿。
 */
static float32_t dsp_saw(float32_t cycles)
{
    /* 局部变量：`whole`：连续相位/周期数的整数部分，用于把周期归一化到 0..1 的小数相位。 */
    int32_t whole = (int32_t)cycles;
    /* 局部变量：`p`：当前连续相位去掉整数周期后的归一化小数相位，范围经修正后为 [0,1)。 */
    float32_t p = cycles - (float32_t)whole;
    if (p < 0.0f) p += 1.0f;
    return 2.0f * p - 1.0f;
}

/**
 * @brief 绘制所有演示页面统一的顶部标题区域。
 * @details 统一界面可以让新增算法页面只关心核心图形。分组表示信号/DSP/XY，标题
 *          表示具体算法/波形；颜色用作该页主视觉色。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param group 顶部左侧的静态分组名字符串；只读借用，不保存指针。
 * @param title 当前页面标题字符串；只读借用，不保存指针。
 * @param color 逻辑RGB565颜色值；真正写入LCD帧缓冲时由显示层处理线序。
 */
static void draw_header(uint16_t *fb, const char *group, const char *title, uint16_t color)
{
    /* 局部变量：`title_x`：页面标题左上角 X 坐标，单位像素；根据文本宽度计算居中位置。 */
    int32_t title_x;

    LCD_FrameClear(fb, 0x0000U);
    /* 旧实现每帧 snprintf("%s  %s")；标题本来就是两个静态字符串，直接分两次绘制可
     * 消除高频 libc 格式化开销，同时视觉结果保持一致。 */
    LCD_FrameDrawText(fb, 3, 3, group, color, 0x0000U, 1U);
    title_x = 3 + (int32_t)(strlen(group) + 2U) * 6;
    LCD_FrameDrawText(fb, title_x, 3, title, color, 0x0000U, 1U);
    LCD_FrameFillRect(fb, 3, 20, (int32_t)LCD_GetWidth() - 6, 1, 0x4208U);
}

/**
 * @brief 绘制轻量时域/频域背景网格。
 * @details 网格故意使用非抗锯齿整数线，因为它只承担参照作用；把 AA 预算留给真正曲线。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 */
static void draw_time_grid(uint16_t *fb)
{
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t top = DSP_PLOT_TOP;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t bottom = (int32_t)LCD_GetHeight() - DSP_PLOT_BOTTOM_MARGIN;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
    int32_t y;
    /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
    int32_t x;

    for (y = top; y <= bottom; y += 24)
        LCD_FrameDrawLine(fb, 0, y, width - 1, y, 0x18C3U);
    for (x = 0; x < width; x += 30)
        LCD_FrameDrawLine(fb, x, top, x, bottom, 0x18C3U);
    LCD_FrameDrawLine(fb, 0, (top + bottom) / 2, width - 1, (top + bottom) / 2, 0x4208U);
}

/**
 * @brief 把归一化幅值映射为 LCD Y 像素坐标。
 * @details LCD Y 轴向下为正，所以数学上的正幅值需要从 center 向上减。映射前先钳位，
 *          可避免极端 DSP 瞬态导致整数坐标溢出或产生超长裁剪线段。

 * @param v 待限制/映射的标量输入值。
 * @param center 波形零值对应的 LCD Y 像素中心。
 * @param amplitude 归一化峰值幅度；演示信号通常使用 0..1，未映射到物理单位。
 */
static int32_t map_y(float32_t v, int32_t center, int32_t amplitude)
{
    v = dsp_clampf(v, -1.15f, 1.15f);
    return center - (int32_t)(v * (float32_t)amplitude);
}

/**
 * @brief 把一维 `float32_t` 样本数组重采样到当前 LCD 绘图区并连接成曲线。
 * @param fb CPU 当前拥有的帧缓冲。
 * @param data 输入样本，通常已归一化到约 [-1,+1]。
 * @param count 输入样本数，至少2点。
 * @param color 逻辑 RGB565 曲线颜色。
 * @param aa 非0使用抗锯齿线；0使用普通整数线。
 *
 * @details X 坐标按 `i/(count-1)` 映射到完整屏宽，因此 DSP 内部采样点数与 LCD 宽度解耦；
 * Y 坐标统一经 map_y() 限幅和翻转。该函数只画当前曲线，不清屏、不提交帧缓冲，
 * 便于滤波前后对比页复用同一背景。
 */
static void draw_trace(uint16_t *fb, const float32_t *data, uint32_t count,
                       uint16_t color, uint8_t aa)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`xfp`：把样本索引映射到屏幕 X 坐标时使用的定点累加器，避免循环内浮点除法。 */
    uint32_t xfp;
    /* 局部变量：`xstep`：相邻输入样本映射到屏幕 X 轴时的 16.16 定点增量；循环内累加以避免重复除法。 */
    uint32_t xstep;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t top = DSP_PLOT_TOP;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t bottom = (int32_t)LCD_GetHeight() - DSP_PLOT_BOTTOM_MARGIN;
    /* 局部变量：`center`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t center = (top + bottom) / 2;
    /* 局部变量：`amplitude`：时域曲线从中心线到上下安全边界可使用的最大像素半幅，预留 4 像素边距。 */
    int32_t amplitude = (bottom - top) / 2 - 4;

    /* 局部变量：`px`：上一采样点/当前轨迹点的 X 坐标；若同一声明还包含 `py`，二者共同保存上一绘制点坐标。 */
    int32_t px, py;

    if (fb == NULL || data == NULL || count < 2U || width < 2) return;

    /* 旧实现每个样本做一次 uint64 除法来计算 X。现在只算一次 16.16 step，后续累加，
     * 最后一项强制落在宽度-1，既消除昂贵除法，又保持全宽覆盖。 */
    xfp = 0U;
    xstep = (uint32_t)(((uint32_t)(width - 1) << 16U) / (count - 1U));
    px = 0;
    py = map_y(data[0], center, amplitude);
    for (i = 1U; i < count; ++i) {
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x;
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y;
        xfp += xstep;
        x = (i + 1U == count) ? (width - 1) : (int32_t)(xfp >> 16U);
        y = map_y(data[i], center, amplitude);
        if (aa) LCD_FrameDrawLineAA(fb, px, py, x, y, color);
        else LCD_FrameDrawLine(fb, px, py, x, y, color);
        px = x;
        py = y;
        dsp_lcd_service_checkpoint(i);
    }
}

/**
 * @brief 统一生成基础信号页所需的时域样本。
 * @param kind DSP_SignalPage 枚举值。
 * @param now_ms 当前系统 Tick，用来产生与 FPS 无关的动画相位。
 * @param dst 输出 float32 样本数组。
 * @param count 输出样本数。
 *
 * @details 每个样本使用归一化横坐标 u=i/(数量-1)，再根据页面类型构造信号。AM/FM/扫频
 *          等都直接计算连续相位，不依赖旧版 64 点整数 LUT，所以高频段不会出现明显索引台阶。
 *          Noise/PRBS 使用确定性哈希，使同一时间桶内重复绘制的画面一致。
 */
static void generate_signal(uint8_t kind, uint32_t now_ms, float32_t *dst, uint32_t count)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`noise_epoch`：噪声图案的时间桶编号；每 35 ms 变化一次，使伪随机噪声随时间缓慢更新。 */
    uint32_t noise_epoch = now_ms / 35U;
    float32_t base_cycles = dsp_period_cycles(now_ms, 1818U); /* 约 0.55 周期/秒。 */

    if (dst == NULL || count < 2U) return;

    /* 高频页面先走专用路径，避免在每个采样点重复 switch 和三角函数。 */
    if (kind == DSP_SIGNAL_SINE) {
        dsp_fill_sine(dst, count, 1.0f, 5.0f, DSP_TWO_PI_F * base_cycles);
        return;
    }
    if (kind == DSP_SIGNAL_SQUARE || kind == DSP_SIGNAL_TRIANGLE || kind == DSP_SIGNAL_SAWTOOTH) {
        /* 局部变量：`p`：本次波形扫描的连续周期相位；每生成一个样本按 `step` 递增。 */
        float32_t p = base_cycles;
        /* 局部变量：`step`：基础周期波形相邻样本之间增加的周期相位，单位“周期/样本”。 */
        float32_t step = 5.0f / (float32_t)(count - 1U);
        for (i = 0U; i < count; ++i, p += step) {
            /* 局部变量：`y`：当前基础波形样本的归一化幅值，最终写入 `dst[i]`，典型范围约 -1..+1。 */
            float32_t y;
            if (kind == DSP_SIGNAL_SQUARE) {
                /* 局部变量：`whole`：连续相位/周期数的整数部分，用于把周期归一化到 0..1 的小数相位。 */
                int32_t whole = (int32_t)p;
                /* 局部变量：`frac`：连续相位的小数部分，范围约 0..1，用于周期内插值。 */
                float32_t frac = p - (float32_t)whole;
                y = (frac < 0.5f) ? 0.88f : -0.88f;
            } else if (kind == DSP_SIGNAL_TRIANGLE) {
                y = 0.90f * dsp_triangle(p);
            } else {
                y = 0.90f * dsp_saw(p);
            }
            dst[i] = y;
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }
    if (kind == DSP_SIGNAL_AM) {
        /* 局部变量：`env`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
        DSP_Oscillator env;
        /* 局部变量：`carrier`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
        DSP_Oscillator carrier;
        dsp_osc_init(&env, dsp_period_phase(now_ms, 6250U),
                     DSP_TWO_PI_F * 1.15f / (float32_t)(count - 1U));
        dsp_osc_init(&carrier, dsp_period_phase(now_ms, 1250U),
                     DSP_TWO_PI_F * 10.0f / (float32_t)(count - 1U));
        for (i = 0U; i < count; ++i) {
            dst[i] = (0.52f + 0.36f * env.s) * carrier.s;
            dsp_osc_advance(&env);
            dsp_osc_advance(&carrier);
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }
    if (kind == DSP_SIGNAL_MULTI_TONE) {

        /* 局部变量：`a`：三组离散振荡器状态 `a/b/c`；分别保存演示信号各正弦分量的递推相位，避免逐样本重复调用昂贵三角函数。 */
        DSP_Oscillator a, b, c;
        dsp_osc_init(&a, dsp_period_phase(now_ms, 4545U), DSP_TWO_PI_F * 3.0f / (float32_t)(count - 1U));
        dsp_osc_init(&b, dsp_period_phase(now_ms, 3226U), DSP_TWO_PI_F * 8.0f / (float32_t)(count - 1U));
        dsp_osc_init(&c, dsp_period_phase(now_ms, 8333U), DSP_TWO_PI_F * 17.0f / (float32_t)(count - 1U));
        for (i = 0U; i < count; ++i) {
            dst[i] = 0.45f * a.s + 0.28f * b.s + 0.18f * c.s;
            dsp_osc_advance(&a); dsp_osc_advance(&b); dsp_osc_advance(&c);
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }
    if (kind == DSP_SIGNAL_CHIRP) {
        dsp_fill_chirp(dst, count, 0.90f, 1.2f, 8.5f, dsp_period_phase(now_ms, 3571U));
        return;
    }
    if (kind == DSP_SIGNAL_IMPULSE_RING) {
        /* 局部变量：`ring`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
        DSP_Oscillator ring;
        /* 局部变量：`scaled`：把毫秒时间放大到事件/符号速率整数域后的 64 位值，避免浮点累计漂移。 */
        uint64_t scaled = (uint64_t)now_ms * 35ULL;
        /* 局部变量：`event_base`：当前随机事件序号的整数基准，用于产生可重复的事件极性。 */
        uint32_t event_base = (uint32_t)(scaled / 100000ULL);
        /* 局部变量：`event_frac`：当前随机事件周期内的 0..1 小数进度。 */
        float32_t event_frac = (float32_t)(scaled % 100000ULL) / 100000.0f;
        /* 局部变量：`q`：当前波形分段/事件周期的归一化相位临时值。 */
        float32_t q = event_frac;
        /* 局部变量：`qstep`：相邻样本跨越的冲激事件归一化相位增量，使整个窗口覆盖 4 个事件周期。 */
        float32_t qstep = 4.0f / (float32_t)(count - 1U);
        dsp_osc_init(&ring, DSP_TWO_PI_F * 8.0f * event_frac,
                     DSP_TWO_PI_F * 32.0f / (float32_t)(count - 1U));
        for (i = 0U; i < count; ++i, q += qstep) {
            /* 局部变量：`local_k`：围绕当前事件基准的局部整数事件偏移，用于叠加相邻脉冲。 */
            int32_t local_k = (int32_t)q;
            /* 局部变量：`local`：当前位置相对当前脉冲事件整数编号 `local_k` 的归一化局部相位，范围约为 `[0, 1)`。 */
            float32_t local = q - (float32_t)local_k;
            /* 局部变量：`env`：当前冲激振铃事件的线性衰减包络，事件前 34% 从 1 衰减到 0，之后保持 0。 */
            float32_t env = (local < 0.34f) ? (1.0f - local / 0.34f) : 0.0f;
            /* 局部变量：`polarity`：由哈希位决定的脉冲正负极性，取 +1 或 -1。 */
            float32_t polarity = (dsp_hash(event_base + (uint32_t)local_k) & 1U) ? 1.0f : -1.0f;
            /* 局部变量：`y`：当前冲激振铃样本的归一化幅值，由事件极性、衰减包络和振荡器共同决定。 */
            float32_t y = polarity * env * ring.s;
            if (local < 0.018f) y = polarity;
            dst[i] = y;
            dsp_osc_advance(&ring);
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }
    if (kind == DSP_SIGNAL_PRBS_ISI) {
        /* 局部变量：`ripple`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
        DSP_Oscillator ripple;
        /* 局部变量：`scaled`：把毫秒时间放大到事件/符号速率整数域后的 64 位值，避免浮点累计漂移。 */
        uint64_t scaled = (uint64_t)now_ms * 4ULL;
        /* 局部变量：`symbol_base`：当前数字符号序号的整数基准。 */
        uint32_t symbol_base = (uint32_t)(scaled / 1000ULL);
        /* 局部变量：`symbol_frac`：当前数字符号周期内的 0..1 小数进度。 */
        float32_t symbol_frac = (float32_t)(scaled % 1000ULL) / 1000.0f;
        dsp_osc_init(&ripple, 0.0f, DSP_TWO_PI_F * 40.0f / (float32_t)(count - 1U));
        for (i = 0U; i < count; ++i) {
            /* 局部变量：`u`：当前样本在整段数据中的归一化位置，通常范围 0..1。 */
            float32_t u = (float32_t)i / (float32_t)(count - 1U);
            /* 局部变量：`symbol`：当前样本对应的离散数字符号编号。 */
            uint32_t symbol = symbol_base + (uint32_t)(u * 40.0f + symbol_frac);
            /* 局部变量：`b0`：当前符号映射得到的目标幅度。 */
            float32_t b0 = (dsp_hash(symbol) & 1U) ? 0.68f : -0.68f;
            /* 局部变量：`bm`：前一个符号的幅度，用于成形/过渡计算。 */
            float32_t bm = (dsp_hash(symbol - 1U) & 1U) ? 1.0f : -1.0f;
            /* 局部变量：`bp`：后一个符号的幅度，用于成形/过渡计算。 */
            float32_t bp = (dsp_hash(symbol + 1U) & 1U) ? 1.0f : -1.0f;
            dst[i] = dsp_clampf(b0 + 0.12f * (bm + bp) + 0.05f * ripple.s, -1.0f, 1.0f);
            dsp_osc_advance(&ripple);
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }
    if (kind == DSP_SIGNAL_DAMPED_SINE) {
        /* 局部变量：`ring`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
        DSP_Oscillator ring;
        /* 局部变量：`offset`：按 5 秒周期计算的连续时间相位，决定阻尼振铃动画当前从哪个相位起始。 */
        float32_t offset = dsp_period_cycles(now_ms, 5000U);
        /* 局部变量：`q`：当前波形分段/事件周期的归一化相位临时值。 */
        float32_t q = offset;
        /* 局部变量：`qstep`：相邻样本跨越的阻尼振铃归一化周期增量，使整个窗口覆盖 3 个局部周期。 */
        float32_t qstep = 3.0f / (float32_t)(count - 1U);
        dsp_osc_init(&ring, DSP_TWO_PI_F * 6.0f * offset,
                     DSP_TWO_PI_F * 18.0f / (float32_t)(count - 1U));
        for (i = 0U; i < count; ++i, q += qstep) {
            /* 局部变量：`k`：当前离散样本/频点/对象下标；具体范围由紧邻循环边界限定。 */
            int32_t k = (int32_t)q;
            /* 局部变量：`local`：当前阻尼正弦周期内的归一化局部相位，等于 `q - floor(q)`，范围约为 `[0, 1)`。 */
            float32_t local = q - (float32_t)k;
            /* 局部变量：`env`：阻尼正弦当前局部周期的衰减包络，随 `local` 增大按有理函数平滑下降。 */
            float32_t env = 1.0f / (1.0f + 4.6f * local);
            dst[i] = 0.95f * env * ring.s;
            dsp_osc_advance(&ring);
            dsp_lcd_service_checkpoint(i);
        }
        return;
    }

    for (i = 0U; i < count; ++i) {
        /* 局部变量：`u`：当前样本在整段数据中的归一化位置，通常范围 0..1。 */
        float32_t u = (float32_t)i / (float32_t)(count - 1U);
        /* 局部变量：`y`：当前 FM/抖动/噪声分支生成的归一化输出样本，写入前会夹紧到 -1..+1。 */
        float32_t y;
        switch (kind) {
        case DSP_SIGNAL_FM: {
            /* 局部变量：`mod_phase`：FM 低频调制项随时间滚动的弧度相位，周期约 8.333 秒。 */
            float32_t mod_phase = dsp_period_phase(now_ms, 8333U);
            /* 局部变量：`carrier_phase`：FM 载波随时间滚动的弧度相位，周期约 1.333 秒。 */
            float32_t carrier_phase = dsp_period_phase(now_ms, 1333U);
            /* 局部变量：`mod`：当前样本使用的低频正弦调制量；由归一化位置 `u` 和调制相位计算，用于形成随位置变化的波形包络。 */
            float32_t mod = 1.35f * arm_sin_f32(DSP_TWO_PI_F * u * 1.15f + mod_phase);
            y = 0.90f * arm_sin_f32(DSP_TWO_PI_F * u * 8.0f + carrier_phase + mod);
            break;
        }
        case DSP_SIGNAL_JITTER: {
            /* 局部变量：`jitter`：当前样本叠加的低幅随机抖动量，用于使演示信号更接近实际噪声。 */
            float32_t jitter = 0.045f * dsp_noise(i / 2U, noise_epoch);
            y = 0.86f * arm_sin_f32(DSP_TWO_PI_F * (u + jitter) * 7.0f + dsp_period_phase(now_ms, 1538U));
            y += 0.07f * dsp_noise(i, noise_epoch);
            break;
        }
        case DSP_SIGNAL_NOISE:
            y = 0.82f * dsp_noise(i, noise_epoch);
            break;
        default:
            y = 0.0f; /* 专用快速路径已处理其余合法枚举；仅为异常 kind 提供安全兜底。 */
            break;
        }
        dst[i] = dsp_clampf(y, -1.0f, 1.0f);
        dsp_lcd_service_checkpoint(i);
    }
}

/**
 * @brief 为滤波/RMS 等 DSP 页面构造“有用信号 + 高频干扰 + 噪声”的统一测试输入。
 * @details 使用统一输入可以让 FIR/Biquad 页面具有可比性；now_ms 只缓慢改变信号相位，
 *          不随实际 LCD 帧率变化。

 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 * @param dst 输出样本数组，容量至少为 `count` 个 float32_t。
 * @param count 需要生成/处理的 float32_t 样本数。
 */
static void generate_noisy_dsp_input(uint32_t now_ms, float32_t *dst, uint32_t count)
{
    /* 局部变量：`low`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator low;
    /* 局部变量：`high`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator high;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`epoch`：噪声/随机序列使用的时间桶编号，保证同一时间窗口内结果可重复。 */
    uint32_t epoch = now_ms / 50U;
    float32_t low_phase = dsp_period_phase(now_ms, 5000U);   /* 0.20 周期/秒。 */
    float32_t high_phase = dsp_period_phase(now_ms, 2326U); /* 约 0.43 周期/秒。 */

    if (dst == NULL || count == 0U) return;
    dsp_osc_init(&low, low_phase, DSP_TWO_PI_F * 8.0f / (float32_t)count);
    dsp_osc_init(&high, high_phase, DSP_TWO_PI_F * 54.0f / (float32_t)count);
    for (i = 0U; i < count; ++i) {
        dst[i] = 0.62f * low.s + 0.21f * high.s + 0.10f * dsp_noise(i, epoch);
        dsp_osc_advance(&low);
        dsp_osc_advance(&high);
        dsp_lcd_service_checkpoint(i);
    }
}

/**
 * @brief 为“输入/输出”双曲线 DSP 页面绘制统一图例。
 * @param fb CPU 当前拥有的帧缓冲。
 * @param a 第一条曲线标签。
 * @param ca 第一条曲线颜色。
 * @param b 第二条曲线标签。
 * @param cb 第二条曲线颜色。
 *
 * @details 图例只解释同一 DSP 操作的输入与结果，不代表历史轨迹叠加；这样既满足“一页一个主题”，
 * 又能在 FIR/Biquad 等页面直接比较处理前后。
 */
static void draw_two_trace_legend(uint16_t *fb, const char *a, uint16_t ca,
                                  const char *b, uint16_t cb)
{
    LCD_FrameDrawLine(fb, 4, 25, 20, 25, ca);
    LCD_FrameDrawText(fb, 23, 22, a, ca, 0x0000U, 0U);
    LCD_FrameDrawLineAA(fb, 106, 25, 122, 25, cb);
    LCD_FrameDrawText(fb, 125, 22, b, cb, 0x0000U, 0U);
}

/**
 * @brief 绘制 FIR 或 Biquad 低通演示页。
 * @param biquad 0=FIR，非0=Biquad。
 * @details 每次绘制先生成相同类型的含噪输入，再调用 CMSIS-DSP 滤波。输入用较淡颜色作参考，
 *          输出用主色显示；二者属于同一个 DSP 主题，不是历史轨迹叠加。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_filter_page(uint16_t *fb, uint8_t biquad, uint32_t now_ms)
{
    /* 局部变量：`in_color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t in_color = 0x5ACBU;
    /* 局部变量：`out_color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t out_color = biquad ? 0x07FFU : 0x07E0U;

    generate_noisy_dsp_input(now_ms, s_input, DSP_PROCESS_SAMPLES);
    if (biquad) {
        /* 实例/系数在 DSP_Demo_Init() 构造一次；每帧只清状态，避免重复初始化。 */
        memset(s_biquad_state, 0, sizeof(s_biquad_state));
        arm_biquad_cascade_df1_f32(&s_biquad, s_input, s_output, DSP_PROCESS_SAMPLES);
        draw_header(fb, "DSP", "BIQUAD LOW-PASS", out_color);
    } else {
        memset(s_fir_state, 0, sizeof(s_fir_state));
        arm_fir_f32(&s_fir, s_input, s_output, DSP_PROCESS_SAMPLES);
        draw_header(fb, "DSP", "FIR LOW-PASS", out_color);
    }
    draw_time_grid(fb);
    draw_two_trace_legend(fb, "IN", in_color, "OUT", out_color);
    draw_trace(fb, s_input, DSP_PROCESS_SAMPLES, in_color, 0U);
    draw_trace(fb, s_output, DSP_PROCESS_SAMPLES, out_color, 1U);
}

/**
 * @brief 构造多音 FFT 输入，并可选汉宁窗。
 * @details 汉宁窗在时域两端趋近 0，用来展示降低频谱泄漏的效果。这里先准备时域数组，
 *          后续 render_fft_page() 再执行 RFFT 与幅值计算。

 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 * @param hann 非零时应用 Hann 窗；0 时保留原始矩形窗，便于对比频谱泄漏。
 */
static void prepare_fft_signal(uint32_t now_ms, uint8_t hann)
{
    /* 局部变量：`tone1`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator tone1;
    /* 局部变量：`tone2`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator tone2;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    dsp_osc_init(&tone1, dsp_period_phase(now_ms, 10000U),
                 DSP_TWO_PI_F * 13.0f / (float32_t)DSP_FFT_SIZE);
    dsp_osc_init(&tone2, dsp_period_phase(now_ms, 7143U),
                 DSP_TWO_PI_F * 37.35f / (float32_t)DSP_FFT_SIZE);
    for (i = 0U; i < DSP_FFT_SIZE; ++i) {
        /* 局部变量：`v`：当前 FFT 输入样本的基础双音叠加值；随后再乘 Hann 窗并写入 FFT 工作缓冲。 */
        float32_t v = 0.70f * tone1.s + 0.36f * tone2.s;
        if (hann) v *= s_hann[i];
        s_fft[i] = v;
        dsp_osc_advance(&tone1);
        dsp_osc_advance(&tone2);
        dsp_lcd_service_checkpoint(i);
    }
}

/**
 * @brief 执行 256 点实数 FFT 并绘制正频率半谱。
 * @details arm_rfft_fast_f32 的输出是打包复数格式；DC/Nyquist 与普通复数频点的
 *          排布不同，因此本函数按 CMSIS-DSP 约定提取有效频点，再转换为可视化幅值。
 *          页面强调相对峰值位置，不把未经标定的屏幕高度当成 dBFS 仪表。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param hann 非零时应用 Hann 窗；0 时保留原始矩形窗，便于对比频谱泄漏。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_fft_page(uint16_t *fb, uint8_t hann, uint32_t now_ms)
{
    /* 局部变量：`k`：当前离散样本/频点/对象下标；具体范围由紧邻循环边界限定。 */
    uint32_t k;
    /* 局部变量：`bins`：实数 FFT 有效的正频率频点数量，即 FFT 点数的一半。 */
    uint32_t bins = DSP_FFT_SIZE / 2U;
    /* 局部变量：`xfp`：把样本索引映射到屏幕 X 坐标时使用的定点累加器，避免循环内浮点除法。 */
    uint32_t xfp = 0U;
    /* 局部变量：`xstep`：相邻输入样本映射到屏幕 X 轴时的 16.16 定点增量；循环内累加以避免重复除法。 */
    uint32_t xstep;
    /* 局部变量：`max_mag`：本轮计算得到的最大值/上界临时量，用于归一化或门限比较。 */
    float32_t max_mag = 1.0e-9f;
    /* 局部变量：`inv_max`：本帧 FFT 最大幅值的倒数，用于把所有频点归一化到 0..1 视觉范围。 */
    float32_t inv_max;
    /* 局部变量：`max_index`：`arm_max_f32()` 返回的最大幅值所在 FFT 频点下标；用于标记主频位置，范围受 `bins` 限制。 */
    uint32_t max_index;
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t top = DSP_PLOT_TOP + 5;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t bottom = (int32_t)LCD_GetHeight() - DSP_PLOT_BOTTOM_MARGIN;
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = bottom - top;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t color = hann ? 0x07FFU : 0xFFE0U;
    /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
    char line[48];

    draw_header(fb, "DSP", hann ? "HANN + RFFT" : "RFFT SPECTRUM", color);
    if (!s_ready) {
        LCD_FrameDrawText(fb, 8, 60, "CMSIS-DSP INIT FAIL", 0xF800U, 0x0000U, 1U);
        return;
    }

    prepare_fft_signal(now_ms, hann);
    arm_rfft_fast_f32(&s_rfft, s_fft, s_aux, 0U);
    s_mag[0] = (s_aux[0] < 0.0f) ? -s_aux[0] : s_aux[0];
    /* 打包格式RFFT: [0]=DC, [1]=Nyquist, 从 [2] 起才是 bin1 的 Re/Im 对。 */
    arm_cmplx_mag_f32(&s_aux[2], &s_mag[1], bins - 1U);
    arm_max_f32(s_mag, bins, &max_mag, &max_index);
    if (max_mag < 1.0e-9f) max_mag = 1.0f;
    inv_max = 1.0f / max_mag;
    xstep = (uint32_t)(((uint32_t)(width - 1) << 16U) / (bins - 1U));

    for (k = 0U; k < bins; ++k) {
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = (k + 1U == bins) ? (width - 1) : (int32_t)(xfp >> 16U);
        /* 局部变量：`norm`：当前 FFT 频点幅值除以本帧最大幅值后的 0..1 归一化结果。 */
        float32_t norm = dsp_clampf(s_mag[k] * inv_max, 0.0f, 1.0f);
        /* 局部变量：`display`：当前 FFT 频点经过幅值缩放/平滑后用于屏幕显示的数值。 */
        float32_t display = 0.0f;
        (void)arm_sqrt_f32(norm, &display); /* 只用于视觉动态范围压缩，不是 dB 标尺。 */
        LCD_FrameDrawLine(fb, x, bottom, x, bottom - (int32_t)(display * (float32_t)height), color);
        xfp += xstep;
        dsp_lcd_service_checkpoint(k);
    }
    {
        /* 局部变量：`w`：状态文本 `line` 的当前写入位置；每次追加前都与 `end` 比较，保证格式化不会越过缓冲区。 */
        char *w = line;
        /* 局部变量：`end`：本地文本缓冲可写范围的最后一个字符位置；所有 append 辅助函数都以它作为严格容量上界。 */
        char *end = line + sizeof(line) - 1U;
        w = dsp_append_text(w, end, "PEAK BIN ");
        w = dsp_append_u32(w, end, max_index, 1U);
        w = dsp_append_text(w, end, " / ");
        w = dsp_append_u32(w, end, bins, 1U);
        *w = '\0';
    }
    LCD_FrameDrawText(fb, 5, 23, line, 0xFFFFU, 0x0000U, 0U);
}

/**
 * @brief 绘制 AM 类信号的包络检测演示。
 * @details 通过绝对值/平滑得到低频包络，再与原调制信号放在同一主题页中对照；该页面用于
 *          直观理解“载波快速振荡、包络缓慢变化”的关系，不作为精密解调器实现。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_envelope_page(uint16_t *fb, uint32_t now_ms)
{
    /* 局部变量：`env_osc`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator env_osc;
    /* 局部变量：`carrier`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator carrier;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`sig_color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t sig_color = 0x5ACBU;
    /* 局部变量：`env_color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t env_color = 0xFFE0U;

    dsp_osc_init(&env_osc, dsp_period_phase(now_ms, 8333U),
                 DSP_TWO_PI_F * 1.4f / (float32_t)DSP_PROCESS_SAMPLES);
    dsp_osc_init(&carrier, dsp_period_phase(now_ms, 2500U),
                 DSP_TWO_PI_F * 15.0f / (float32_t)DSP_PROCESS_SAMPLES);
    for (i = 0U; i < DSP_PROCESS_SAMPLES; ++i) {
        /* 局部变量：`env`：AM 演示中当前样本的正值包络幅度，由低频 `env_osc` 映射得到。 */
        float32_t env = 0.42f + 0.34f * env_osc.s;
        s_input[i] = env * carrier.s;
        dsp_osc_advance(&env_osc);
        dsp_osc_advance(&carrier);
        dsp_lcd_service_checkpoint(i);
    }
    arm_abs_f32(s_input, s_aux, DSP_PROCESS_SAMPLES);
    memset(s_fir_state, 0, sizeof(s_fir_state));
    arm_fir_f32(&s_fir, s_aux, s_output, DSP_PROCESS_SAMPLES);
    arm_scale_f32(s_output, 1.75f, s_output, DSP_PROCESS_SAMPLES);

    draw_header(fb, "DSP", "ENVELOPE", env_color);
    draw_time_grid(fb);
    draw_two_trace_legend(fb, "AM", sig_color, "ENV", env_color);
    draw_trace(fb, s_input, DSP_PROCESS_SAMPLES, sig_color, 0U);
    draw_trace(fb, s_output, DSP_PROCESS_SAMPLES, env_color, 1U);
}

/**
 * @brief 调用 CMSIS-DSP 相关运算并绘制自相关形态。
 * @details 周期信号在零延迟和整数周期附近会出现相关峰。为控制 M7 绘图/计算成本，相关输入
 *          只使用 DSP_AUTOCORR_SAMPLES 点，输出长度固定为 2*N-1。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_autocorr_page(uint16_t *fb, uint32_t now_ms)
{
    /* 局部变量：`osc`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator osc;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`max_abs`：本轮计算得到的最大值/上界临时量，用于归一化或门限比较。 */
    float32_t max_abs;
    /* 局部变量：`inv`：自相关序列最大绝对值的倒数，用于把相关曲线归一化到显示幅度范围。 */
    float32_t inv;

    dsp_osc_init(&osc, dsp_period_phase(now_ms, 6667U),
                 DSP_TWO_PI_F * 7.0f / (float32_t)DSP_AUTOCORR_SAMPLES);
    for (i = 0U; i < DSP_AUTOCORR_SAMPLES; ++i) {
        s_input[i] = 0.82f * osc.s + 0.12f * dsp_noise(i, now_ms / 80U);
        dsp_osc_advance(&osc);
        dsp_lcd_service_checkpoint(i);
    }
    arm_correlate_f32(s_input, DSP_AUTOCORR_SAMPLES,
                      s_input, DSP_AUTOCORR_SAMPLES, s_corr);
    max_abs = dsp_absmax(s_corr, DSP_AUTOCORR_OUTPUT);
    if (max_abs < 1.0e-9f) max_abs = 1.0f;
    inv = 1.0f / max_abs;
    arm_scale_f32(s_corr, inv, s_corr, DSP_AUTOCORR_OUTPUT);

    draw_header(fb, "DSP", "AUTOCORRELATION", 0xF81FU);
    draw_time_grid(fb);
    draw_trace(fb, s_corr, DSP_AUTOCORR_OUTPUT, 0xF81FU, 1U);
}

/**
 * @brief 计算并显示 RMS、峰值等统计量，同时绘制对应输入波形。
 * @details RMS 使用 CMSIS-DSP arm_rms_f32；峰值用样本扫描得到。数值用于演示实时统计概念，
 *          未经过 ADC 量程/物理单位标定，因此显示的是归一化幅值。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_rms_page(uint16_t *fb, uint32_t now_ms)
{
    /* 局部变量：`rms`：当前信号计算得到的均方根幅值。 */
    float32_t rms = 0.0f;
    /* 局部变量：`peak`：当前信号计算得到的绝对峰值。 */
    float32_t peak;
    /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
    char line[48];

    generate_noisy_dsp_input(now_ms, s_input, DSP_PROCESS_SAMPLES);
    arm_rms_f32(s_input, DSP_PROCESS_SAMPLES, &rms);
    peak = dsp_absmax(s_input, DSP_PROCESS_SAMPLES);

    draw_header(fb, "DSP", "RMS / PEAK", 0x07FFU);
    draw_time_grid(fb);
    draw_trace(fb, s_input, DSP_PROCESS_SAMPLES, 0x07FFU, 1U);
    {
        /* 局部变量：`rms_milli`：RMS 浮点值放大 1000 后的整数表示，便于无浮点 printf 地格式化三位小数。 */
        uint32_t rms_milli = (uint32_t)(dsp_clampf(rms, 0.0f, 9.999f) * 1000.0f + 0.5f);
        /* 局部变量：`peak_milli`：峰值浮点值放大 1000 后的整数表示，便于无浮点 printf 地格式化三位小数。 */
        uint32_t peak_milli = (uint32_t)(dsp_clampf(peak, 0.0f, 9.999f) * 1000.0f + 0.5f);
        /* 局部变量：`w`：滤波结果状态文本 `line` 的当前写指针；只向 `end` 之前追加整数/小数片段。 */
        char *w = line;
        /* 局部变量：`end`：本地文本缓冲可写范围的最后一个字符位置；所有 append 辅助函数都以它作为严格容量上界。 */
        char *end = line + sizeof(line) - 1U;
        w = dsp_append_text(w, end, "RMS ");
        w = dsp_append_u32(w, end, rms_milli / 1000U, 1U);
        if (w < end) *w++ = '.';
        w = dsp_append_u32(w, end, rms_milli % 1000U, 3U);
        w = dsp_append_text(w, end, " PEAK ");
        w = dsp_append_u32(w, end, peak_milli / 1000U, 1U);
        if (w < end) *w++ = '.';
        w = dsp_append_u32(w, end, peak_milli % 1000U, 3U);
        *w = '\0';
    }
    LCD_FrameDrawText(fb, 5, 23, line, 0xFFFFU, 0x0000U, 0U);
}

/**
 * @brief 初始化 DSP 演示后端。
 * @details 一次性初始化固定 256 点 RFFT、FIR/Biquad 实例，并预计算固定汉宁窗。
 *          这样动画帧只清滤波状态/ 执行算法，不再反复构造 CMSIS 实例或计算 256 个 cos。
 *          若 RFFT 初始化失败，s_ready 保持0，系统信息页/状态可见。
 */
void DSP_Demo_Init(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`fft_status`：CMSIS-DSP FFT 实例初始化返回状态，用于阻止未成功配置时进入 FFT 页面。 */
    arm_status fft_status;

    /* 固定实例/窗函数只初始化一次。原实现每帧重复 FIR/Biquad 初始化和汉宁 cos 计算。 */
    fft_status = arm_rfft_fast_init_256_f32(&s_rfft);
    arm_fir_init_f32(&s_fir, DSP_FIR_TAPS, s_fir_coeffs, s_fir_state, DSP_PROCESS_SAMPLES);
    arm_biquad_cascade_df1_init_f32(&s_biquad, 1U, s_biquad_coeffs, s_biquad_state);
    for (i = 0U; i < DSP_FFT_SIZE; ++i) {
        s_hann[i] = 0.5f - 0.5f * arm_cos_f32(DSP_TWO_PI_F * (float32_t)i /
                                               (float32_t)(DSP_FFT_SIZE - 1U));
    }
    s_ready = (fft_status == ARM_MATH_SUCCESS) ? 1U : 0U;
}

/** 返回 CMSIS-DSP 后端初始化结果；详细使用语义见 dsp_demo.h。 */
uint8_t DSP_Demo_IsReady(void) { return s_ready; }

/** 返回状态页使用的静态后端名称；字符串只读且无需释放。 */
const char *DSP_Demo_GetBackendName(void) { return "CMSIS-DSP F32"; }

/**
 * @brief 把信号枚举值转换成只读标题。
 * @param index 信号枚举下标；合法范围为 0..DSP_SIGNAL_COUNT-1。
 * @return 对应的静态标题字符串；越界时返回安全占位符 "SIGNAL"。
 */
const char *DSP_Demo_GetSignalTitle(uint8_t index)
{
    return (index < DSP_SIGNAL_COUNT) ? s_signal_titles[index] : "SIGNAL";
}

/**
 * @brief 把 DSP 处理枚举值转换成只读标题。
 * @param index DSP 处理枚举下标；合法范围为 0..DSP_PROCESS_COUNT-1。
 * @return 对应的静态标题字符串；越界时返回安全占位符 "DSP"。
 */
const char *DSP_Demo_GetProcessTitle(uint8_t index)
{
    return (index < DSP_PROCESS_COUNT) ? s_process_titles[index] : "DSP";
}

/**
 * @brief 把李萨如图形枚举值转换成只读标题。
 * @param index 李萨如图形枚举下标；合法范围为 0..DSP_LISSAJOUS_COUNT-1。
 * @return 对应的静态标题字符串；越界时返回安全占位符 "LISSAJOUS"。
 */
const char *DSP_Demo_GetLissajousTitle(uint8_t index)
{
    return (index < DSP_LISSAJOUS_COUNT) ? s_lissajous_titles[index] : "LISSAJOUS";
}

/**
 * @brief 绘制指定基础信号页面到 CPU 当前拥有的帧缓冲。
 * @details 函数内部完成清屏、标题、网格、样本生成、像素重采样和 AA 曲线连接。它不会提交
 *          帧缓冲，也不会等待 SPI DMA；所有权交接仍由应用层/LCD 驱动完成。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param index `DSP_SignalPage` 页面索引；越界值会回退到 `DSP_SIGNAL_SINE`，不会访问标题/调色板表外。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
void DSP_Demo_RenderSignal(uint16_t *frame, uint8_t index, uint32_t now_ms)
{
    static const uint16_t palette[DSP_SIGNAL_COUNT] = {
        0x07FFU, 0xFFE0U, 0x07E0U, 0xFD20U, 0xF81FU, 0x07FFU, 0xFFFFU,
        0xAFE5U, 0xF81FU, 0xFFE0U, 0xBDF7U, 0x07E0U, 0xFD20U
    };
    /* 局部变量：`color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t color;
    if (index >= DSP_SIGNAL_COUNT) index = DSP_SIGNAL_SINE;
    color = palette[index];

    draw_header(frame, "SIGNAL", DSP_Demo_GetSignalTitle(index), color);
    draw_time_grid(frame);
    generate_signal(index, now_ms, s_input, DSP_PROCESS_SAMPLES);
    draw_trace(frame, s_input, DSP_PROCESS_SAMPLES, color, 1U);
}

/**
 * @brief 根据 DSP_ProcessPage 分派具体 CMSIS-DSP 算法页面。
 * @details 索引越界时使用安全默认路径/标题，不允许通过错误页号导致数组越界。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param index `DSP_ProcessPage` 页面索引；越界值会回退到 FIR 低通页面。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
void DSP_Demo_RenderProcess(uint16_t *frame, uint8_t index, uint32_t now_ms)
{
    if (index >= DSP_PROCESS_COUNT) index = DSP_PROCESS_FIR_LOWPASS;
    switch (index) {
    case DSP_PROCESS_FIR_LOWPASS:      render_filter_page(frame, 0U, now_ms); break;
    case DSP_PROCESS_BIQUAD_LOWPASS:   render_filter_page(frame, 1U, now_ms); break;
    case DSP_PROCESS_FFT_SPECTRUM:     render_fft_page(frame, 0U, now_ms); break;
    case DSP_PROCESS_HANN_FFT:         render_fft_page(frame, 1U, now_ms); break;
    case DSP_PROCESS_ENVELOPE:         render_envelope_page(frame, now_ms); break;
    case DSP_PROCESS_AUTOCORRELATION:  render_autocorr_page(frame, now_ms); break;
    default:                            render_rms_page(frame, now_ms); break;
    }
}

/**
 * @brief 绘制时间驱动的动态李萨如 XY 轨迹。
 *
 * @details
 * 参数方程为 x=A*sin(a*t+增量)，y=B*sin(b*t)。每个页面固定整数频率比 a:b，动态量只
 * 包括相位增量、轻微 X/Y 幅值呼吸和沿轨迹移动的当前位置亮点。这样闭合瓣数仍由频率比
 * 决定，同时真机画面具有连续运动感。
 *
 * now_ms 先对有限时间窗口取模再转 float32_t，避免系统运行很久以后大 Tick 转浮点
 * 导致低位时间分辨率丢失。420 个参数点按顺序用 AA 线相连，最后显式闭合轨迹。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param index `DSP_LissajousPage` 页面索引；越界值会回退到 1:1 轨迹并使用安全标题。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
void DSP_Demo_RenderLissajous(uint16_t *frame, uint8_t index, uint32_t now_ms)
{
    /* 局部变量：`xosc`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator xosc;
    /* 局部变量：`yosc`：当前 DSP 波形生成使用的递推振荡器/信号中间状态；每次渲染都会重新建立。 */
    DSP_Oscillator yosc;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    /* 局部变量：`a`：Lissajous 图形的 X/Y 频率整数比 `a:b`；由当前演示模式选择，决定轨迹瓣数和闭合形状。 */
    uint32_t a = 1U, b = 1U;
    /* 局部变量：`phase_period_ms`：时间量，单位毫秒；只在 `DSP_Demo_RenderLissajous()` 本次调用内作为快照/计算中间值。 */
    uint32_t phase_period_ms = 6830U;
    /* 局部变量：`amp_period_x_ms`：时间量，单位毫秒；只在 `DSP_Demo_RenderLissajous()` 本次调用内作为快照/计算中间值。 */
    uint32_t amp_period_x_ms = 15325U;
    /* 局部变量：`amp_period_y_ms`：时间量，单位毫秒；只在 `DSP_Demo_RenderLissajous()` 本次调用内作为快照/计算中间值。 */
    uint32_t amp_period_y_ms = 18464U;
    /* 局部变量：`delta_base`：Lissajous X/Y 两路的基础相位差，单位弧度；默认 π/2。 */
    float32_t delta_base = DSP_PI_F * 0.5f;
    /* 局部变量：`delta_depth`：动态相位差围绕 `delta_base` 摆动的最大幅度，单位弧度。 */
    float32_t delta_depth = DSP_PI_F * 0.5f;
    /* 局部变量：`delta`：当前帧实际采用的 Lissajous X/Y 相位差，单位弧度。 */
    float32_t delta;
    /* 局部变量：`amp_x`：Lissajous X 轴正弦分量的显示幅度。 */
    float32_t amp_x;
    /* 局部变量：`amp_y`：Lissajous Y 轴正弦分量的显示幅度。 */
    float32_t amp_y;
    /* 局部变量：`mod_phase`：用于缓慢调制 Lissajous 相位差/幅度的时间相位，单位弧度。 */
    float32_t mod_phase = 0.0f;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`left`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t left = 18;
    /* 局部变量：`right`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t right = width - 18;
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t top = DSP_PLOT_TOP + 2;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int32_t bottom = height - DSP_PLOT_BOTTOM_MARGIN;
    /* 局部变量：`cx`：Lissajous 绘图区中心 X 坐标，单位像素。 */
    int32_t cx = (left + right) / 2;
    /* 局部变量：`cy`：Lissajous 绘图区中心 Y 坐标，单位像素。 */
    int32_t cy = (top + bottom) / 2;
    /* 局部变量：`rx`：Lissajous 绘图区可用的 X 方向半径，单位像素；由左右边界减去 3 像素安全余量得到。 */
    int32_t rx = (right - left) / 2 - 3;
    /* 局部变量：`ry`：Lissajous 绘图允许使用的 Y 半径，预留边框安全距离。 */
    int32_t ry = (bottom - top) / 2 - 3;

    /* 局部变量：`px`：上一采样点/当前轨迹点的 X 坐标；若同一声明还包含 `py`，二者共同保存上一绘制点坐标。 */
    int32_t px = 0, py = 0;
    /* 局部变量：`color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint16_t color = 0x07FFU;
    /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
    char line[48];

    if (index >= DSP_LISSAJOUS_COUNT) index = DSP_LISSAJOUS_PHASE_SWEEP_1_1;

    /* 每个调制量使用自己的完整整数周期：Tick 回绕/局部周期回绕处相位严格连续，不再有旧版
     * “120秒统一截断但各速度不是其整数周期”导致的周期性跳变。 */
    switch (index) {
    case DSP_LISSAJOUS_PHASE_SWEEP_1_1:
        a = 1U; b = 1U; delta_base = DSP_PI_F * 0.5f; delta_depth = DSP_PI_F * 0.5f;
        phase_period_ms = 6830U; amp_period_x_ms = 15325U; amp_period_y_ms = 18464U;
        mod_phase = 0.10f; color = 0x07FFU; break;
    case DSP_LISSAJOUS_CIRCLE_1_1:
        a = 1U; b = 1U; delta_base = DSP_PI_F * 0.5f; delta_depth = 0.40f;
        phase_period_ms = 8607U; amp_period_x_ms = 16982U; amp_period_y_ms = 20460U;
        mod_phase = 0.85f; color = 0x07E0U; break;
    case DSP_LISSAJOUS_RATIO_1_2:
        a = 1U; b = 2U; delta_base = DSP_PI_F * 0.5f; delta_depth = 0.62f;
        phase_period_ms = 9378U; amp_period_x_ms = 14612U; amp_period_y_ms = 17605U;
        mod_phase = 1.20f; color = 0xFFE0U; break;
    case DSP_LISSAJOUS_RATIO_2_3:
        a = 2U; b = 3U; delta_base = DSP_PI_F * 0.36f; delta_depth = 0.58f;
        phase_period_ms = 10300U; amp_period_x_ms = 16111U; amp_period_y_ms = 19411U;
        mod_phase = 1.75f; color = 0xF81FU; break;
    case DSP_LISSAJOUS_RATIO_3_4:
        a = 3U; b = 4U; delta_base = DSP_PI_F * 0.28f; delta_depth = 0.54f;
        phase_period_ms = 11023U; amp_period_x_ms = 17952U; amp_period_y_ms = 21630U;
        mod_phase = 2.10f; color = 0xFD20U; break;
    case DSP_LISSAJOUS_RATIO_3_5:
        a = 3U; b = 5U; delta_base = DSP_PI_F * 0.42f; delta_depth = 0.50f;
        phase_period_ms = 11855U; amp_period_x_ms = 19040U; amp_period_y_ms = 22941U;
        mod_phase = 2.55f; color = 0x07FFU; break;
    default:
        a = 4U; b = 5U; delta_base = DSP_PI_F * 0.31f; delta_depth = 0.48f;
        phase_period_ms = 12823U; amp_period_x_ms = 20268U; amp_period_y_ms = 24420U;
        mod_phase = 2.95f; color = 0xFFFFU; break;
    }

    delta = delta_base + delta_depth * arm_sin_f32(dsp_period_phase(now_ms, phase_period_ms));
    amp_x = 0.90f + 0.045f * arm_sin_f32(dsp_period_phase(now_ms, amp_period_x_ms) + mod_phase);
    amp_y = 0.90f + 0.045f * arm_sin_f32(dsp_period_phase(now_ms, amp_period_y_ms) + mod_phase + 1.35f);

    draw_header(frame, "XY DYNAMIC", DSP_Demo_GetLissajousTitle(index), color);
    LCD_FrameDrawLine(frame, left, cy, right, cy, 0x2945U);
    LCD_FrameDrawLine(frame, cx, top, cx, bottom, 0x2945U);
    LCD_FrameDrawLine(frame, left, top, right, top, 0x18C3U);
    LCD_FrameDrawLine(frame, right, top, right, bottom, 0x18C3U);
    LCD_FrameDrawLine(frame, right, bottom, left, bottom, 0x18C3U);
    LCD_FrameDrawLine(frame, left, bottom, left, top, 0x18C3U);

    /* 420点轨迹使用两条正弦递推器：每帧只在初始化时求有限次 sin/cos，循环内全部是乘加。 */
    dsp_osc_init(&xosc, delta,
                 DSP_TWO_PI_F * (float32_t)a / (float32_t)(DSP_LISSAJOUS_POINTS - 1U));
    dsp_osc_init(&yosc, 0.0f,
                 DSP_TWO_PI_F * (float32_t)b / (float32_t)(DSP_LISSAJOUS_POINTS - 1U));
    for (i = 0U; i < DSP_LISSAJOUS_POINTS; ++i) {
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = cx + (int32_t)(amp_x * xosc.s * (float32_t)rx);
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = cy - (int32_t)(amp_y * yosc.s * (float32_t)ry);
        if (i != 0U) LCD_FrameDrawLineAA(frame, px, py, x, y, color);
        px = x;
        py = y;
        dsp_osc_advance(&xosc);
        dsp_osc_advance(&yosc);
        dsp_lcd_service_checkpoint(i);
    }

    {
        /* 局部变量：`cursor_t`：Lissajous 动态游标使用的周期相位，随时间循环。 */
        float32_t cursor_t = dsp_period_phase(now_ms, 4200U);
        /* 局部变量：`xf`：动态游标当前 X 方向连续信号值，尚未映射到像素坐标。 */
        float32_t xf = amp_x * arm_sin_f32((float32_t)a * cursor_t + delta);
        /* 局部变量：`yf`：动态游标当前 Y 方向连续信号值，尚未映射到像素坐标。 */
        float32_t yf = amp_y * arm_sin_f32((float32_t)b * cursor_t);
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = cx + (int32_t)(xf * (float32_t)rx);
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = cy - (int32_t)(yf * (float32_t)ry);
        LCD_FrameFillRect(frame, x - 2, y - 2, 5, 5, 0xFFFFU);
        LCD_FrameFillRect(frame, x - 1, y - 1, 3, 3, color);
    }

    {
        /* 局部变量：`w`：Lissajous 标题/参数文本 `line` 的当前写指针；由 `end` 作为严格尾后上界。 */
        char *w = line;
        /* 局部变量：`end`：本地文本缓冲可写范围的最后一个字符位置；所有 append 辅助函数都以它作为严格容量上界。 */
        char *end = line + sizeof(line) - 1U;
        /* 局部变量：`phase_deg`：当前 Lissajous 相位差从弧度换算得到的整数角度，仅用于界面文本显示。 */
        int32_t phase_deg = (int32_t)(delta * 180.0f / DSP_PI_F);
        w = dsp_append_text(w, end, "x:y=");
        w = dsp_append_u32(w, end, a, 1U);
        if (w < end) *w++ = ':';
        w = dsp_append_u32(w, end, b, 1U);
        w = dsp_append_text(w, end, " ph=");
        w = dsp_append_i32(w, end, phase_deg);
        w = dsp_append_text(w, end, "deg DYN");
        *w = '\0';
    }
    LCD_FrameDrawText(frame, 4, 22, line, 0xFFFFU, 0x0000U, 0U);
}
