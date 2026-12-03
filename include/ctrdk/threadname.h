/* Optional thread naming for ctr-devkit's own threads. An app that keeps a thread registry defines
 * ctrdk_thread_name_self (strong); without it the calls do nothing (weak reference).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_THREADNAME_H
#define CTRDK_THREADNAME_H

#ifdef __cplusplus
extern "C" {
#endif

/* Called first thing on a ctr-devkit thread, with a short name ("watchdog"). */
void ctrdk_thread_name_self(const char* name) __attribute__((weak));
#define ctrdk_thread_name_self_opt(name) \
    do {                                 \
        if (ctrdk_thread_name_self) {    \
            ctrdk_thread_name_self(name); \
        }                                \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif
