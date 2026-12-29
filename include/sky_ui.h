/*
 * sky_ui.h - iOS 悬浮球 + 参数面板（纯 C 通过 Objective-C 运行时驱动 UIKit）
 */
#ifndef SKY_UI_H
#define SKY_UI_H

int  sky_ui_start(void);
void sky_ui_stop(void);
const char *sky_ui_diag(void);

#endif
