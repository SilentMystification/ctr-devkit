/* ctr-devkit crash: the library's process-ending primitives, in one file (tools/port3ds/lint_sanity.py rule "exitprim"
 * allows them here and in the app's exit controller only). An app with an exit controller (CrashConfig.on_exit_request)
 * never reaches this: the controller ends the process after the GPU is idle or reset and released.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <3ds.h>

#include "ctrdk/crash.h"

void ctrdk_crash_end_process(bool chainload) {
    if (chainload) {
        aptExit(); /* tells APT the application closes and runs the chainloader if one is set */
    }
    svcExitProcess();
    for (;;) {
    }
}
