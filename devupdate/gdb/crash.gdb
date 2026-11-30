# ctr-devkit debugger: run to the next stop (a fault, svcBreak, a breakpoint, the end), unattended
# (devupdate.py debug gdb --crash; with --launch the game starts under the debugger, so a crash at
# boot is caught at its first instruction's thread). Report the stop and every thread, then
# detach: the fault happens again without the debugger and the app's own crash handler runs.
# SPDX-License-Identifier: MIT
continue
echo == stop\n
bt 24
info registers
x/6i $pc - 12
echo == all threads\n
thread apply all bt 12
detach
