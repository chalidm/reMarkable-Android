#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Chalid Raqami
# Shadows AOSP's /system/bin/extra_free_kbytes.sh, which must not run here.
#
# The stock script emulates the removed extra_free_kbytes sysctl by converting
# it into a watermark_scale_factor, and it does so *additively*:
#
#     watermark_scale_new = watermark_scale + watermark_delta
#
# reading the current value and adding to it. On a normal phone that runs once
# per boot against a kernel that starts at the default, so it is harmless.
#
# This is not a phone. /proc is remounted by Android's init inside the
# container, which shadows the read-only /proc/sys bind runc set up, so the
# write lands on the *host* kernel - and the host kernel is not reset when the
# container restarts. ActivityManagerService asks for ~41 MB of headroom here,
# which works out at a delta of about 222, so every Android restart added
# another 222 to a value that never went back down:
#
#     10 -> 232 -> 454 -> ... -> 2680 after a day of container restarts
#
# At 2680 the kernel keeps 27% of RAM permanently free, reclaiming constantly
# to hold that line. Around 1.5 GB sat unused while every process was evicted
# and immediately faulted back in from compressed squashfs; PSI memory stalls
# ran at 40-49% "full", and lmkd started killing foreground processes with
# "device is not responding" - the launcher and SystemUI in a restart loop,
# which is what an unusable tablet looks like.
#
# VM tuning belongs to the host, which owns the kernel. runtime-prepare sets
# the watermark itself at container start, so this deliberately does nothing.
exit 0
