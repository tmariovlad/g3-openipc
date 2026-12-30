// SPDX-License-Identifier: MIT
// Copyright (c) 2026 LAP87 and contributors (https://github.com/LAP87/OpenDJI, sdr/s2_ap_hook.c)
/*
 * What the hook needs of the machine it runs on: registers, barriers, interrupts, and the firmware's functions. Apart from
 * hook.c, so that a test on a computer can put a simulated radio in its place (test/hook/radio_sim.h).
 */
#ifndef OIPC_G3_CPU_H
#define OIPC_G3_CPU_H

#include <stdint.h>
#include "g3_fw.h"

typedef int      (*omc_init_fn)(void);
typedef int      (*kal_task_create_fn)(void **handle, const void *attr);
typedef void     (*vtask_delay_fn)(uint32_t ticks);
typedef uint32_t (*xtask_tick_fn)(void);
typedef void    *(*dev_find_name_fn)(const char *name);
typedef void    *(*dev_open_id_fn)(uint32_t dev_id, uint16_t flags);
typedef int      (*dev_read_fn)(void *dev, uint32_t off, void *buf, uint32_t len);
typedef int      (*dev_write_fn)(void *dev, uint32_t off, const void *buf, uint32_t len);

/* The firmware's functions (Thumb: bit 0 set) */
#define STOCK_OMC_INIT   ((omc_init_fn)TG_SYMBOLS_OMC_INIT)
#define KAL_TASK_CREATE  ((kal_task_create_fn)TG_SYMBOLS_KAL_TASK_CREATE)
#define VTASK_DELAY      ((vtask_delay_fn)TG_SYMBOLS_VTASK_DELAY)
#define XTASK_GET_TICK   ((xtask_tick_fn)TG_SYMBOLS_XTASK_GET_TICK)
#define DEV_FIND_NAME    ((dev_find_name_fn)TG_SYMBOLS_DEV_FIND_NAME)
#define DEV_OPEN_ID      ((dev_open_id_fn)TG_SYMBOLS_DEV_OPEN_ID)
#define DEV_READ         ((dev_read_fn)TG_SYMBOLS_DEV_READ)
#define DEV_WRITE        ((dev_write_fn)TG_SYMBOLS_DEV_WRITE)

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define REG16(addr) (*(volatile uint16_t *)(uintptr_t)(addr))

/* What runs once a request or less: small instead of fast, the image has 24 KiB */
#define COLD __attribute__((noinline, minsize))

#define cpu_dsb()     __asm__ volatile("dsb sy" ::: "memory")
#define cpu_isb()     __asm__ volatile("isb sy" ::: "memory")
#define cpu_wfi()     __asm__ volatile("wfi" ::: "memory")
#define cpu_nop()     __asm__ volatile("nop" ::: "memory")
#define cpu_irq_off() __asm__ volatile("cpsid i" ::: "memory")
#define cpu_irq_on()  __asm__ volatile("cpsie i" ::: "memory")

#endif /* OIPC_G3_CPU_H */
