/**
 * @file cube_demo.c
 * @brief 基于 CMSIS-DSP 快速三角函数和 LCD 帧缓冲绘图接口实现三维旋转立方体动画。
 *
 * @details
 * 本文件刻意把三维数学和 LCD 传输解耦。`Cube_Demo_Render()` 只在当前由 CPU 合法持有的帧缓冲
 * 中生成像素，真正的 D-缓存写回、SPI5 DMA 提交和双帧缓冲翻转仍由应用层/LCD 驱动负责。
 *
 * 一帧图像按下面顺序生成：
 * 1. 把 `HAL_GetTick()` 对三个不同周期取模，得到 X/Y/Z 三轴连续旋转角；
 * 2. 对单位立方体的 8 个顶点执行 X→Y→Z 三次旋转；
 * 3. 把旋转后的顶点通过简单针孔模型投影到 LCD 二维坐标；
 * 4. 对 6 个面计算旋转后法向量、可见性和平均深度；
 * 5. 对可见面按“远到近”排序，并把每个四边形拆成两个三角形做扫描线填充；
 * 6. 最后重画可见面的轮廓边，避免相邻面填充时把边线覆盖掉；
 * 7. 叠加标题、中心十字和说明文字，作为显示方向、几何裁剪和连续刷新观察基准。
 *
 * 这里不使用 Z-缓冲区。立方体是严格凸多面体，因此对可见面按平均深度执行画家算法即可得到
 * 正确遮挡关系，同时显著减少一块与 LCD 同尺寸的深度缓冲内存和逐像素浮点比较开销。
 */

#include "cube_demo.h"

#include "lcd.h"

#include "arm_math.h"

#include <stddef.h>
#include <stdint.h>

/** 一圈的单精度弧度值；只用于把毫秒周期映射到旋转角。 */
#define CUBE_TWO_PI_F                  6.28318530717958647692f
/** 立方体顶点总数；固定为标准立方体的八个角。 */
#define CUBE_VERTEX_COUNT              8U
/** 立方体面总数；每个面在渲染时拆成两个三角形。 */
#define CUBE_FACE_COUNT                6U
/** 每个四边形面的顶点数。 */
#define CUBE_FACE_VERTEX_COUNT         4U
/** 相机位于物体坐标系 +Z 方向的距离；必须大于旋转后顶点的最大 Z，避免透视分母接近零。 */
#define CUBE_CAMERA_DISTANCE           4.20f
/** 投影缩放占 LCD 较短边的比例；与相机距离共同决定立方体在屏幕上的视觉尺寸。 */
#define CUBE_PROJECTION_SCALE_RATIO    1.05f
/** X 轴完整旋转周期，故意与另外两轴互质/不同步，避免动画很快重复。 */
#define CUBE_ROTATE_X_PERIOD_MS        7100U
/** Y 轴完整旋转周期。 */
#define CUBE_ROTATE_Y_PERIOD_MS        5300U
/** Z 轴完整旋转周期。 */
#define CUBE_ROTATE_Z_PERIOD_MS        11300U
/** 页面标题和立方体之间保留的上边距，防止模型穿过文本。 */
#define CUBE_CONTENT_TOP               28
/** 应用层页脚占用屏幕底部区域时给模型保留的安全边距。 */
#define CUBE_CONTENT_BOTTOM_MARGIN     24

/**
 * @brief 三维浮点向量/顶点。
 *
 * @details 坐标采用右手系；原始立方体中心位于原点，三个分量的范围均为 [-1,+1]。
 */
typedef struct {
    float32_t x; /**< 当前点在三维物体坐标系中的 X 分量；正方向在投影后大致朝屏幕右侧。 */
    float32_t y; /**< 当前点在三维物体坐标系中的 Y 分量；正方向在投影后大致朝屏幕下方。 */
    float32_t z; /**< 当前点在三维物体坐标系中的 Z 分量；数值越大表示越靠近位于 +Z 的虚拟相机。 */
} CubeVec3;

/**
 * @brief 一个顶点完成透视投影后的二维结果。
 */
typedef struct {
    int32_t x;   /**< 投影后的 LCD 逻辑 X 坐标，允许暂时落在屏幕外，由底层绘图接口负责裁剪。 */
    int32_t y;   /**< 投影后的 LCD 逻辑 Y 坐标，允许暂时落在屏幕外。 */
    float32_t z; /**< 对应旋转后三维顶点的 Z 深度，供面深度排序使用，不是帧缓冲像素值。 */
} CubeProjectedVertex;

/**
 * @brief 立方体一个四边形面的静态拓扑定义。
 */
typedef struct {
    uint8_t vertex[CUBE_FACE_VERTEX_COUNT]; /**< 该面的四个顶点索引，按照面外法向一致的环绕顺序保存。 */
    uint16_t color565;                      /**< 该面的逻辑 RGB565 填充颜色；真正写帧缓冲时由 LCD接口转换为线序。 */
} CubeFace;

/**
 * @brief 每一帧临时生成的面可见性/排序信息。
 */
typedef struct {
    uint8_t face_index; /**< 指向 `s_cube_faces` 的面索引；排序只移动这个轻量索引，不复制完整拓扑。 */
    uint8_t visible;    /**< 非零表示该面的外法向朝向相机，本帧需要填充和描边。 */
    float32_t depth;    /**< 四个旋转后顶点 Z 的平均值；数值较小的面离相机更远，应先绘制。 */
} CubeFaceRuntime;

/**
 * @brief 扫描线三角形填充使用的二维整数点。
 */
typedef struct {
    int32_t x; /**< 三角形顶点的 LCD X 坐标。 */
    int32_t y; /**< 三角形顶点的 LCD Y 坐标。 */
} CubePoint2D;

/** 标准单位立方体的八个静态顶点；运行时从此表读取并写入独立旋转结果，不修改本表。 */

static const CubeVec3 s_cube_vertices[CUBE_VERTEX_COUNT] = {
    { -1.0f, -1.0f, -1.0f }, /* 顶点0：左上后。 */
    {  1.0f, -1.0f, -1.0f }, /* 顶点1：右上后。 */
    {  1.0f,  1.0f, -1.0f }, /* 顶点2：右下后。 */
    { -1.0f,  1.0f, -1.0f }, /* 顶点3：左下后。 */
    { -1.0f, -1.0f,  1.0f }, /* 顶点4：左上前。 */
    {  1.0f, -1.0f,  1.0f }, /* 顶点5：右上前。 */
    {  1.0f,  1.0f,  1.0f }, /* 顶点6：右下前。 */
    { -1.0f,  1.0f,  1.0f }  /* 顶点7：左下前。 */
};

/**
 * 六个面的顶点环绕顺序已经统一为“从立方体外部观察时保持同一法向约定”。
 * 每面使用不同的高饱和 RGB565，旋转时可以直接观察各面遮挡是否正确。
 */

static const CubeFace s_cube_faces[CUBE_FACE_COUNT] = {
    { { 0U, 3U, 2U, 1U }, 0x39E7U }, /* 后面：深灰，通常只在大角度转动时露出边缘。 */
    { { 4U, 5U, 6U, 7U }, 0xF800U }, /* 前面：红色。 */
    { { 0U, 4U, 7U, 3U }, 0x07E0U }, /* 左面：绿色。 */
    { { 1U, 2U, 6U, 5U }, 0x001FU }, /* 右面：蓝色。 */
    { { 0U, 1U, 5U, 4U }, 0xFFE0U }, /* 上面：黄色。 */
    { { 3U, 7U, 6U, 2U }, 0xF81FU }  /* 下面：品红色。 */
};

/** 固定页面标题；返回静态地址可避免每帧动态格式化/分配字符串。 */

static const char s_cube_title[] = "3D ROTATING CUBE";

/**
 * @brief 把系统 Tick 映射到指定毫秒周期内的 0..2π 连续相位。
 *
 * @param now_ms    当前系统毫秒 Tick。
 * @param period_ms 一个完整旋转周期的毫秒数，调用处均保证非零。
 * @return 当前周期相位，单位为弧度。
 *
 * @details 先用整数取模再转换成 float32，可以避免系统运行数天后直接把巨大 Tick 转成单精度
 * 浮点而损失低位时间精度。无符号 Tick 回绕只会改变取模相位，不会造成内存或状态异常。
 */
static float32_t cube_phase(uint32_t now_ms, uint32_t period_ms)
{
    uint32_t local_ms = now_ms % period_ms; /**< 当前旋转周期内部的毫秒位置，用于限制浮点数幅度。 */
    return CUBE_TWO_PI_F * (float32_t)local_ms / (float32_t)period_ms;
}

/**
 * @brief 对一个三维点依次执行 X、Y、Z 三轴旋转。
 *
 * @param input 原始三维顶点。
 * @param sx    X 轴角度的正弦值。
 * @param cx    X 轴角度的余弦值。
 * @param sy    Y 轴角度的正弦值。
 * @param cy    Y 轴角度的余弦值。
 * @param sz    Z 轴角度的正弦值。
 * @param cz    Z 轴角度的余弦值。
 * @return 完成三轴旋转后的三维坐标。
 *
 * @details 三角函数在每帧只计算六次；八个顶点全部复用这些正余弦值，避免逐顶点重复调用
 * `arm_sin_f32()`/`arm_cos_f32()`。旋转顺序属于动画视觉设计的一部分，修改顺序会得到不同轨迹。
 */
static CubeVec3 cube_rotate_vertex(CubeVec3 input,
                                   float32_t sx, float32_t cx,
                                   float32_t sy, float32_t cy,
                                   float32_t sz, float32_t cz)
{
    CubeVec3 after_x; /**< 完成 X 轴旋转的中间坐标，仍处于三维物体空间。 */
    CubeVec3 after_y; /**< 在 `after_x` 基础上继续完成 Y 轴旋转的中间坐标。 */
    CubeVec3 output;  /**< 最终完成 Z 轴旋转后返回给调用者的坐标。 */

    after_x.x = input.x;
    after_x.y = input.y * cx - input.z * sx;
    after_x.z = input.y * sx + input.z * cx;

    after_y.x = after_x.x * cy + after_x.z * sy;
    after_y.y = after_x.y;
    after_y.z = -after_x.x * sy + after_x.z * cy;

    output.x = after_y.x * cz - after_y.y * sz;
    output.y = after_y.x * sz + after_y.y * cz;
    output.z = after_y.z;
    return output;
}

/**
 * @brief 把旋转后的三维点通过针孔相机模型投影到 LCD 二维平面。
 *
 * @param input 三维旋转结果。
 * @param center_x 立方体投影区域的水平中心。
 * @param center_y 立方体投影区域的垂直中心。
 * @param scale     由 LCD 较短边推导出的像素缩放因子。
 * @return 二维像素坐标和原始 Z 深度。
 */
static CubeProjectedVertex cube_project_vertex(CubeVec3 input,
                                                int32_t center_x,
                                                int32_t center_y,
                                                float32_t scale)
{
    CubeProjectedVertex projected; /**< 本顶点最终投影结果，包含二维像素位置和用于排序的三维深度。 */
    float32_t denominator = CUBE_CAMERA_DISTANCE - input.z; /**< 相机到该顶点沿观察轴的距离；越小表示顶点越靠近相机。 */
    float32_t perspective; /**< 透视缩放系数；近处顶点数值更大，从而产生真实的近大远小效果。 */

    if (denominator < 0.50f) denominator = 0.50f;
    perspective = scale / denominator;
    projected.x = center_x + (int32_t)(input.x * perspective);
    projected.y = center_y + (int32_t)(input.y * perspective);
    projected.z = input.z;
    return projected;
}

/**
 * @brief 计算一个面的旋转后可见性和平均深度。
 *
 * @param rotated    八个旋转后三维顶点数组。
 * @param face_index 需要分析的面索引。
 * @return 面的可见标志和平均 Z 深度。
 *
 * @details 通过前三个顶点构造两个边向量并叉乘得到外法向，再让法向与“面中心→相机”的向量点乘。
 * 点乘大于零表示该面的外侧朝向相机。该判定完全在三维空间完成，不依赖屏幕 Y 轴向下等二维约定。
 */
static CubeFaceRuntime cube_measure_face(const CubeVec3 rotated[CUBE_VERTEX_COUNT], uint8_t face_index)
{
    const CubeFace *face = &s_cube_faces[face_index]; /**< 当前静态面拓扑定义，只读访问其四个顶点索引和颜色。 */
    CubeVec3 p0 = rotated[face->vertex[0]]; /**< 当前面的第一个旋转后顶点，作为边向量和面中心计算基准。 */
    CubeVec3 p1 = rotated[face->vertex[1]]; /**< 当前面的第二个旋转后顶点。 */
    CubeVec3 p2 = rotated[face->vertex[2]]; /**< 当前面的第三个旋转后顶点。 */
    CubeVec3 p3 = rotated[face->vertex[3]]; /**< 当前面的第四个旋转后顶点。 */
    CubeVec3 edge_a; /**< 从 p0 指向 p1 的第一条面内边向量。 */
    CubeVec3 edge_b; /**< 从 p0 指向 p2 的第二条面内边向量。 */
    CubeVec3 normal; /**< 两条边叉乘得到的旋转后外法向量，不需要归一化即可用于点乘符号判断。 */
    CubeVec3 center; /**< 四个顶点的几何中心，用于构造指向虚拟相机的观察向量。 */
    CubeVec3 to_camera; /**< 从当前面中心指向位于 (0,0,CUBE_CAMERA_DISTANCE) 的相机向量。 */
    float32_t facing; /**< 外法向和观察向量的点积；大于零代表该面正面朝向相机。 */
    CubeFaceRuntime runtime; /**< 返回给排序/绘制阶段的本帧面状态。 */

    edge_a.x = p1.x - p0.x;
    edge_a.y = p1.y - p0.y;
    edge_a.z = p1.z - p0.z;
    edge_b.x = p2.x - p0.x;
    edge_b.y = p2.y - p0.y;
    edge_b.z = p2.z - p0.z;

    normal.x = edge_a.y * edge_b.z - edge_a.z * edge_b.y;
    normal.y = edge_a.z * edge_b.x - edge_a.x * edge_b.z;
    normal.z = edge_a.x * edge_b.y - edge_a.y * edge_b.x;

    center.x = (p0.x + p1.x + p2.x + p3.x) * 0.25f;
    center.y = (p0.y + p1.y + p2.y + p3.y) * 0.25f;
    center.z = (p0.z + p1.z + p2.z + p3.z) * 0.25f;
    to_camera.x = -center.x;
    to_camera.y = -center.y;
    to_camera.z = CUBE_CAMERA_DISTANCE - center.z;
    facing = normal.x * to_camera.x + normal.y * to_camera.y + normal.z * to_camera.z;

    runtime.face_index = face_index;
    runtime.visible = (uint8_t)(facing > 0.0f ? 1U : 0U);
    runtime.depth = center.z;
    return runtime;
}

/**
 * @brief 把可见面按平均深度从远到近排序，供画家算法依次覆盖。
 *
 * @param faces 六个面的运行时状态数组，函数会原地改变数组顺序。
 *
 * @details 数组只有六项，使用插入排序比引入通用 `qsort()` 更小、更确定，也不需要函数指针。
 * 不可见面仍保留在数组中，但实际绘制阶段会跳过，因此排序不需要额外压缩数组。

 */
static void cube_sort_faces(CubeFaceRuntime faces[CUBE_FACE_COUNT])
{
    uint32_t i; /**< 插入排序外层下标，从第二个元素开始逐项插入已经有序的前缀。 */

    for (i = 1U; i < CUBE_FACE_COUNT; ++i) {
        CubeFaceRuntime key = faces[i]; /**< 当前准备插入有序前缀的面状态临时副本。 */
        uint32_t j = i; /**< 从当前位置向前寻找插入点的移动下标。 */
        while (j > 0U && faces[j - 1U].depth > key.depth) {
            faces[j] = faces[j - 1U];
            --j;
        }
        faces[j] = key;
    }
}

/**
 * @brief 交换两个二维点，用于把三角形顶点按 Y 坐标排序。
 *
 * @param a 第一个点，函数返回时可能与 b 交换。
 * @param b 第二个点。
 */
static void cube_swap_point(CubePoint2D *a, CubePoint2D *b)
{
    CubePoint2D temporary = *a; /**< 保存交换前的第一个点，防止覆盖后丢失。 */
    *a = *b;
    *b = temporary;
}

/**
 * @brief 用逐扫描线水平线段填充一个实心三角形。
 *
 * @param frame    当前 CPU 独占的 LCD 帧缓冲。
 * @param p0       三角形第一个二维顶点。
 * @param p1       三角形第二个二维顶点。
 * @param p2       三角形第三个二维顶点。
 * @param color565 逻辑 RGB565 填充色。
 *
 * @details
 * 算法先按 Y 排序三个顶点，然后对每一条扫描线分别在线性插值的“长边”和“当前短边”上求交点，
 * 最后调用 `LCD_FrameDrawLine()` 画水平线段。底层线段接口自带屏幕裁剪，因此旋转时即使某个顶点
 * 临时越过边界也不会写出帧缓冲。退化成水平线或零面积三角形时会自然跳过除零路径。
 */
static void cube_fill_triangle(uint16_t *frame,
                               CubePoint2D p0,
                               CubePoint2D p1,
                               CubePoint2D p2,
                               uint16_t color565)
{
    int32_t total_height; /**< 排序后最高点到最低点的总扫描线高度，用于长边插值。 */
    int32_t y; /**< 当前正在填充的 LCD 扫描线 Y 坐标。 */

    if (p0.y > p1.y) cube_swap_point(&p0, &p1);
    if (p1.y > p2.y) cube_swap_point(&p1, &p2);
    if (p0.y > p1.y) cube_swap_point(&p0, &p1);

    total_height = p2.y - p0.y;
    if (total_height == 0) {
        int32_t min_x = p0.x; /**< 完全水平退化三角形的最左端 X。 */
        int32_t max_x = p0.x; /**< 完全水平退化三角形的最右端 X。 */
        if (p1.x < min_x) min_x = p1.x;
        if (p2.x < min_x) min_x = p2.x;
        if (p1.x > max_x) max_x = p1.x;
        if (p2.x > max_x) max_x = p2.x;
        LCD_FrameDrawLine(frame, min_x, p0.y, max_x, p0.y, color565);
        return;
    }

    for (y = p0.y; y <= p2.y; ++y) {
        uint8_t lower_half = (uint8_t)((y > p1.y || p1.y == p0.y) ? 1U : 0U); /**< 当前扫描线是否已经进入 p1→p2 的下半三角形。 */
        int32_t segment_start_y = lower_half ? p1.y : p0.y; /**< 当前短边线段的起点 Y。 */
        int32_t segment_end_y = lower_half ? p2.y : p1.y; /**< 当前短边线段的终点 Y。 */
        int32_t segment_height = segment_end_y - segment_start_y; /**< 当前短边在 Y 方向的高度，决定短边插值分母。 */
        float32_t alpha = (float32_t)(y - p0.y) / (float32_t)total_height; /**< 当前扫描线在整条长边 p0→p2 上的归一化位置。 */
        float32_t beta = 0.0f; /**< 当前扫描线在本半区短边上的归一化位置；水平短边时保持零。 */
        int32_t xa; /**< 当前扫描线与长边 p0→p2 的 X 交点。 */
        int32_t xb; /**< 当前扫描线与上半 p0→p1 或下半 p1→p2 短边的 X 交点。 */

        if (segment_height != 0) beta = (float32_t)(y - segment_start_y) / (float32_t)segment_height;
        xa = p0.x + (int32_t)((float32_t)(p2.x - p0.x) * alpha);
        if (lower_half)
            xb = p1.x + (int32_t)((float32_t)(p2.x - p1.x) * beta);
        else
            xb = p0.x + (int32_t)((float32_t)(p1.x - p0.x) * beta);

        if (xa > xb) {
            int32_t temporary_x = xa; /**< 保证水平线段按照左端点到右端点的顺序传给 LCD 绘图接口。 */
            xa = xb;
            xb = temporary_x;
        }
        LCD_FrameDrawLine(frame, xa, y, xb, y, color565);
    }
}

/**
 * @brief 填充一个投影后的四边形立方体面。
 *
 * @param frame      当前帧缓冲。
 * @param projected  八个顶点的二维投影数组。
 * @param face       要绘制的四边形面拓扑。
 *
 * @details 四边形按 0-1-2 和 0-2-3 拆成两个三角形。立方体每个面始终共面且凸，
 * 因而固定对角线拆分不会产生自交。两个三角形使用同一颜色，视觉上仍是完整平面。

 */
static void cube_fill_face(uint16_t *frame,
                           const CubeProjectedVertex projected[CUBE_VERTEX_COUNT],
                           const CubeFace *face)
{
    CubePoint2D p0 = { projected[face->vertex[0]].x, projected[face->vertex[0]].y }; /**< 四边形第0个投影顶点。 */
    CubePoint2D p1 = { projected[face->vertex[1]].x, projected[face->vertex[1]].y }; /**< 四边形第1个投影顶点。 */
    CubePoint2D p2 = { projected[face->vertex[2]].x, projected[face->vertex[2]].y }; /**< 四边形第2个投影顶点。 */
    CubePoint2D p3 = { projected[face->vertex[3]].x, projected[face->vertex[3]].y }; /**< 四边形第3个投影顶点。 */

    cube_fill_triangle(frame, p0, p1, p2, face->color565);
    cube_fill_triangle(frame, p0, p2, p3, face->color565);
}

/**
 * @brief 重画一个可见面的四条轮廓边。
 *
 * @param frame      当前帧缓冲。
 * @param projected  八个投影顶点。
 * @param face       当前可见面。
 * @param edge_color 轮廓线逻辑 RGB565 颜色。

 */
static void cube_draw_face_edges(uint16_t *frame,
                                 const CubeProjectedVertex projected[CUBE_VERTEX_COUNT],
                                 const CubeFace *face,
                                 uint16_t edge_color)
{
    uint32_t edge; /**< 四边形内部的边序号，0..3；下一顶点通过 `(edge+1)&3` 环回。 */

    for (edge = 0U; edge < CUBE_FACE_VERTEX_COUNT; ++edge) {
        uint8_t a = face->vertex[edge]; /**< 当前边的起点在八顶点数组中的索引。 */
        uint8_t b = face->vertex[(edge + 1U) & 3U]; /**< 当前边的终点索引；最后一条边自动回到第0顶点。 */
        LCD_FrameDrawLineAA(frame,
                            projected[a].x, projected[a].y,
                            projected[b].x, projected[b].y,
                            edge_color);
    }
}

/**
 * @brief 绘制轻量背景参考网格和屏幕中心十字。
 *
 * @param frame 当前帧缓冲。
 * @param width 当前 LCD 逻辑宽度。
 * @param height 当前 LCD 逻辑高度。
 *
 * @details 网格能够帮助肉眼判断立方体是否存在撕裂、跳帧、方向翻转或局部坐标异常；
 * 使用暗灰色普通线段，避免背景本身成为主要绘图负担。
 */
static void cube_draw_background(uint16_t *frame, int32_t width, int32_t height)
{
    int32_t x; /**< 当前准备绘制的竖向参考网格 X 坐标。 */
    int32_t y; /**< 当前准备绘制的横向参考网格 Y 坐标。 */
    int32_t center_x = width / 2; /**< LCD 逻辑水平中心，用于十字基准线。 */
    int32_t center_y = (CUBE_CONTENT_TOP + height - CUBE_CONTENT_BOTTOM_MARGIN) / 2; /**< 排除标题/页脚后的动画区域垂直中心。 */

    LCD_FrameClear(frame, 0x0000U);
    for (x = 0; x < width; x += 24) LCD_FrameDrawLine(frame, x, CUBE_CONTENT_TOP, x, height - CUBE_CONTENT_BOTTOM_MARGIN, 0x1082U);
    for (y = CUBE_CONTENT_TOP; y < height - CUBE_CONTENT_BOTTOM_MARGIN; y += 24) LCD_FrameDrawLine(frame, 0, y, width - 1, y, 0x1082U);
    LCD_FrameDrawLine(frame, center_x - 8, center_y, center_x + 8, center_y, 0x4208U);
    LCD_FrameDrawLine(frame, center_x, center_y - 8, center_x, center_y + 8, 0x4208U);
}

/**
 * @brief 在帧缓冲中生成当前时刻的一帧三维立方体动画。
 *
 * @param frame   当前由 CPU 所有的 LCD 帧缓冲。
 * @param now_ms  当前系统毫秒 Tick。
 */
void Cube_Demo_Render(uint16_t *frame, uint32_t now_ms)
{
    int32_t width; /**< 当前 LCD 逻辑宽度；从驱动运行时接口读取，兼容 240x240/240x320 两种编译配置。 */
    int32_t height; /**< 当前 LCD 逻辑高度。 */
    int32_t center_x; /**< 立方体透视投影的水平中心。 */
    int32_t center_y; /**< 立方体透视投影的垂直中心，避开顶部标题和底部应用层页脚。 */
    int32_t shorter_side; /**< LCD 宽高中的较小值，用来让模型在横屏/竖屏上保持近似相同视觉占比。 */
    float32_t scale; /**< 由较短边计算的透视像素缩放系数。 */
    float32_t angle_x; /**< 当前帧绕 X 轴旋转的弧度角。 */
    float32_t angle_y; /**< 当前帧绕 Y 轴旋转的弧度角。 */
    float32_t angle_z; /**< 当前帧绕 Z 轴旋转的弧度角。 */
    float32_t sx; /**< `angle_x` 的正弦值，本帧八个顶点共享。 */
    float32_t cx; /**< `angle_x` 的余弦值。 */
    float32_t sy; /**< `angle_y` 的正弦值。 */
    float32_t cy; /**< `angle_y` 的余弦值。 */
    float32_t sz; /**< `angle_z` 的正弦值。 */
    float32_t cz; /**< `angle_z` 的余弦值。 */
    CubeVec3 rotated[CUBE_VERTEX_COUNT]; /**< 八个顶点完成三轴旋转后的三维工作数组，仅在当前函数栈内存在。 */
    CubeProjectedVertex projected[CUBE_VERTEX_COUNT]; /**< 八个顶点完成透视投影后的二维工作数组。 */
    CubeFaceRuntime face_runtime[CUBE_FACE_COUNT]; /**< 六个面的本帧可见性和深度排序工作数组。 */
    uint32_t i; /**< 多个固定小数组循环复用的通用下标。 */

    if (frame == NULL) return;

    width = (int32_t)LCD_GetWidth();
    height = (int32_t)LCD_GetHeight();
    if (width <= 0 || height <= (CUBE_CONTENT_TOP + CUBE_CONTENT_BOTTOM_MARGIN)) return;

    center_x = width / 2;
    center_y = (CUBE_CONTENT_TOP + height - CUBE_CONTENT_BOTTOM_MARGIN) / 2;
    shorter_side = (width < height) ? width : height;
    scale = (float32_t)shorter_side * CUBE_PROJECTION_SCALE_RATIO;

    angle_x = cube_phase(now_ms, CUBE_ROTATE_X_PERIOD_MS);
    angle_y = cube_phase(now_ms, CUBE_ROTATE_Y_PERIOD_MS);
    angle_z = cube_phase(now_ms, CUBE_ROTATE_Z_PERIOD_MS);
    sx = arm_sin_f32(angle_x);
    cx = arm_cos_f32(angle_x);
    sy = arm_sin_f32(angle_y);
    cy = arm_cos_f32(angle_y);
    sz = arm_sin_f32(angle_z);
    cz = arm_cos_f32(angle_z);

    cube_draw_background(frame, width, height);
    LCD_FrameDrawText(frame, 5, 5, s_cube_title, 0xFFFFU, 0x0000U, 1U);
    LCD_FrameDrawText(frame, 5, height - 39, "X/Y/Z + PERSPECTIVE", 0xBDF7U, 0x0000U, 0U);

    for (i = 0U; i < CUBE_VERTEX_COUNT; ++i) {
        rotated[i] = cube_rotate_vertex(s_cube_vertices[i], sx, cx, sy, cy, sz, cz);
        projected[i] = cube_project_vertex(rotated[i], center_x, center_y, scale);
    }

    for (i = 0U; i < CUBE_FACE_COUNT; ++i) face_runtime[i] = cube_measure_face(rotated, (uint8_t)i);
    cube_sort_faces(face_runtime);

    for (i = 0U; i < CUBE_FACE_COUNT; ++i) {
        uint8_t face_index = face_runtime[i].face_index; /**< 深度排序后的当前静态面索引。 */
        if (!face_runtime[i].visible) continue;
        cube_fill_face(frame, projected, &s_cube_faces[face_index]);
    }

    for (i = 0U; i < CUBE_FACE_COUNT; ++i) {
        uint8_t face_index = face_runtime[i].face_index; /**< 再次按同一深度顺序取得可见面，用于最后重画轮廓。 */
        if (!face_runtime[i].visible) continue;
        cube_draw_face_edges(frame, projected, &s_cube_faces[face_index], 0xFFFFU);
    }
}

/**
 * @brief 返回立方体页面固定标题。
 *
 * @return 指向模块静态只读标题字符串的指针。
 */
const char *Cube_Demo_GetTitle(void)
{
    return s_cube_title;
}
