obj-m += rm_sync_fence.o
RM_SYNC_FENCE_INCLUDE ?= $(src)/../../../android/vendor/remarkable/ferrari/framebridge/include
ccflags-y += -I$(RM_SYNC_FENCE_INCLUDE)
# WARN_ON_ONCE embeds __FILE__ even without debug information. Keep both
# macro and debug paths independent of the maintainer's build directory.
ccflags-y += -ffile-prefix-map=$(src)=/usr/src/remarkable-android/kernel/modules/rm_sync_fence
