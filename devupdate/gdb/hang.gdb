# ctr-devkit debugger: a hang, unattended (devupdate.py debug gdb --hang).
# The game is stopped where it hangs: every thread's backtrace and registers, then detach (the
# game goes on; the supervisor's watchdog decides what happens next).
# SPDX-License-Identifier: MIT
echo == threads\n
info threads
echo == backtraces\n
thread apply all bt 24
echo == registers\n
thread apply all info registers
detach
