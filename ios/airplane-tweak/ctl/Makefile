ARCHS = arm64
TARGET = iphone:clang:16.5:16.0
THEOS_PACKAGE_SCHEME = rootless

include $(THEOS)/makefiles/common.mk

TOOL_NAME = airplane-ctl

airplane-ctl_FILES = main.c
airplane-ctl_INSTALL_PATH = /usr/bin

include $(THEOS_MAKE_PATH)/tool.mk
