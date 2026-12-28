/*
 * SPDX-FileCopyrightText: 2021-2026 LAT Project Authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/**
 * @file latx-signal.h
 * @author Hanlu Li <heuleehanlu@gmail.com>
 * @brief JRRA-unlink header file
 */
#ifndef _LATX_SIGNAL_H_
#define _LATX_SIGNAL_H_

#include <inttypes.h>
#include "qemu/osdep.h"
#include "exec/exec-all.h"
void unlink_direct_jmp(TranslationBlock *tb);
#ifdef CONFIG_LATX_TU
void unlink_tu_jmp(TranslationBlock *tb);
#endif
void tb_exit_to_qemu(ucontext_t *uc);
#endif /* _LATX_SIGNAL_H_ */
