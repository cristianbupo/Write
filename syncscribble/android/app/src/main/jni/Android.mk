#include $(call all-subdir-makefiles)

# Note that symlinking source dirs is a terrible idea which can create a huge mess when trying to open files,
#  esp. when debugging
# the repository's top folder, six levels above this file, so that the build works from any checkout
WRITE_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../../../../../..)
include $(WRITE_ROOT)/SDL/Android.mk
include $(WRITE_ROOT)/syncscribble/Makefile
