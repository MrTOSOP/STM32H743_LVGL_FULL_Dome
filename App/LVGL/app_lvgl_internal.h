#ifndef APP_LVGL_INTERNAL_H
#define APP_LVGL_INTERNAL_H

/**
 * @file app_lvgl_internal.h
 * @brief App 主调度器专用的 LVGL Page SDK 内部接口；普通页面禁止包含。
 */

#include "app_lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 仅由 `App_Run()` 在 `LVGL_Port_ServiceAfterLCD()` 完整返回后的固定安全点调用。
 * @warning 不属于业务 API；不要从 event/timer/build callback 或普通页面代码调用。
 */
void AppLVGL_InternalServiceAtSafePoint(void);

#ifdef __cplusplus
}
#endif

#endif
