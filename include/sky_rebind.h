/*
 * sky_rebind.h - 异常端口自检对抗（fishhook 风格 Mach-O 符号重绑定）
 *
 * 目标：hook libsystem_kernel 的 task_get_exception_ports / thread_get_exception_ports，
 *       对 EXC_MASK_BREAKPOINT 条目的查询结果做脱敏，避免游戏检测到我们的 Mach 异常端口。
 */
#ifndef SKY_REBIND_H
#define SKY_REBIND_H

int sky_rebind_exception_ports(int enable);

#endif /* SKY_REBIND_H */
