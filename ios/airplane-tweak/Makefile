ARCHS = arm64
TARGET = iphone:clang:16.5:16.0
THEOS_PACKAGE_SCHEME = rootless

include $(THEOS)/makefiles/common.mk

TWEAK_NAME = AirplaneToggle

AirplaneToggle_FILES = Tweak.x
AirplaneToggle_CFLAGS = -fobjc-arc
AirplaneToggle_FRAMEWORKS = Foundation

include $(THEOS_MAKE_PATH)/tweak.mk

SUBPROJECTS += ctl
include $(THEOS_MAKE_PATH)/aggregate.mk
