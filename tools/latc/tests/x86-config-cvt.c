#include <stdint.h>

volatile double config_input = 7.25;
volatile uint32_t config_sink;

__attribute__((noinline, used)) uint32_t config_integer(uint32_t value)
{
    for (uint32_t i = 0; i < 64; i++) value = value * 3u + i;
    return value;
}

__attribute__((noinline, used)) uint32_t config_cvt(void)
{
    config_sink += (uint32_t)config_input;
    return config_sink;
}

__attribute__((noinline, used)) uint32_t config_extra(uint32_t value)
{
    for (uint32_t i = 0; i < 17; i++) value ^= value << 3;
    return value + 9;
}

__attribute__((noinline, used)) uint32_t config_extra_cvt(void)
{
    return (uint32_t)(config_input * 2.0);
}

__attribute__((noreturn)) void _start(void)
{
    config_sink = config_integer(19) ^ config_cvt();
    register long syscall_number asm("rax") = 60;
    register long status asm("rdi") = 0;
    asm volatile("syscall" : : "r"(syscall_number), "r"(status) : "memory");
    __builtin_unreachable();
}
