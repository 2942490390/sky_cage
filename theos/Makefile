# Theos 真机构建（在已安装 Theos 的越狱 iOS / macOS 上执行 make package）
ARCHS = arm64 arm64e
TARGET = iphone:clang:latest:14.0
INSTALL_TARGET_PROCESSES = Sky

include $(THEOS)/makefiles/common.mk

TWEAK_NAME = SkyCage
SkyCage_FILES = Tweak.xm ../src/sky_config.c ../src/sky_matrix.c \
                ../src/sky_hwbrk.c ../src/sky_rebind.c ../src/sky_ui.c \
                ../src/sky_entry.c
SkyCage_CFLAGS = -fobjc-arc -I../include
SkyCage_FRAMEWORKS = Foundation

include $(THEOS_MAKE_PATH)/tweak.mk
