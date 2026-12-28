/*
 * Tweak.xm - Theos 注入入口（直接复用 ../src 下的跨平台核心实现）
 */
#import <Foundation/Foundation.h>
#include "sky_entry.h"

%ctor {
    @autoreleasepool {
        NSLog(@"[sky_cage] iOS %s ctor, armed=%d", sky_cage_version(), sky_cage_main());
    }
}
