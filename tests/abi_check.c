/*
 * tests/abi_check.c - 交叉编译期 ABI 结构尺寸/偏移断言（不运行，仅 -fsyntax-only）
 *
 * 这些结构错一个字段都会在真机上造成崩溃或异常处理失败：
 *   - mach_msg_header_t 必须 24 字节（含 msgh_voucher_port）
 *   - MIG 异常请求 88 字节、回复 36 字节、端口描述符 12 字节且 name 在起始处
 *   - ARM_THREAD_STATE64=272B(68 字)、ARM_DEBUG_STATE64=520B(130 字)
 * 构建时由 build.sh 自动执行。
 */
#include "sky_mach.h"
#include <stddef.h>

_Static_assert(sizeof(sky_mach_msg_header_t) == 24, "mach_msg_header_t must be 24 bytes");
_Static_assert(sizeof(sky_msg_port_desc_t) == 12, "mach_msg_port_descriptor_t must be 12 bytes");
_Static_assert(offsetof(sky_exc_request_t, thread) == 0x1C, "thread desc @0x1C");
_Static_assert(offsetof(sky_exc_request_t, thread.name) == 0x1C, "thread port name @0x1C");
_Static_assert(offsetof(sky_exc_request_t, task) == 0x28, "task desc @0x28");
_Static_assert(offsetof(sky_exc_request_t, task.name) == 0x28, "task port name @0x28");
_Static_assert(offsetof(sky_exc_request_t, exception) == 0x3C, "exception @0x3C");
_Static_assert(offsetof(sky_exc_request_t, code) == 0x48, "code[2] @0x48");
_Static_assert(sizeof(sky_exc_request_t) == 88, "exception request must be 88 bytes");
_Static_assert(sizeof(sky_exc_reply_t) == 36, "exception reply must be 36 bytes");
/* EXCEPTION_IDENTITY_PROTECTED 请求（mach_exception_raise_identity_protected） */
_Static_assert(sizeof(sky_exc_prot_req_t) == 80, "protected request must be 80 bytes");
_Static_assert(offsetof(sky_exc_prot_req_t, task_token) == 0x1C, "task token desc @0x1C");
_Static_assert(offsetof(sky_exc_prot_req_t, thread_id) == 0x30, "thread_id @0x30");
_Static_assert(offsetof(sky_exc_prot_req_t, exception) == 0x38, "exception @0x38");
_Static_assert(offsetof(sky_exc_prot_req_t, code) == 0x40, "code[2] @0x40");
_Static_assert(sizeof(sky_thread_ident_info_t) == 24, "thread_identifier_info must be 24 bytes");
_Static_assert(sizeof(struct timeval) == 16, "Darwin timeval must be 16 bytes");
_Static_assert(sizeof(arm_thread_state64_t) == 272, "arm_thread_state64 must be 272 bytes");
_Static_assert(sizeof(arm_debug_state64_t) == 520, "arm_debug_state64 must be 520 bytes");
_Static_assert(ARM_THREAD_STATE64_COUNT == 68, "ARM_THREAD_STATE64_COUNT must be 68");
_Static_assert(ARM_DEBUG_STATE64_COUNT == 130, "ARM_DEBUG_STATE64_COUNT must be 130");
_Static_assert(MACH_MSG_TYPE_MAKE_SEND == 20, "MACH_MSG_TYPE_MAKE_SEND must be 20");
_Static_assert(MACH_MSG_TYPE_MOVE_SEND_ONCE == 18, "MACH_MSG_TYPE_MOVE_SEND_ONCE must be 18");

int sky_abi_check_dummy(void) { return 0; }
