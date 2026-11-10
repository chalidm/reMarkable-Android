.PHONY: all baseline splash-assets xovi-assets configure build test verify verify-source verify-build clean

# RM_TARGET selects the tablet. RM_STOCK_BASE selects one of the stock OS
# releases in config/stock-bases.env for the kernel, host services, sidebar menu
# and host payload; when it is not set, RM_STOCK_BASE_DEFAULT applies. The
# Android images do not depend on it. docs/OS_UPDATES.md has the full procedure.
RM_TARGET ?= ferrari
BUILD_DIR ?= build/host-$(RM_TARGET)
export RM_TARGET

all: build

# Produce and verify the branch-specific, pinned reMarkable Android target from
# config/target.env. This is intentionally explicit because it is a large
# cross-build; the ordinary `all` target remains the quick host build.
baseline:
	./scripts/check-host-deps.sh
	./scripts/build-splash-assets.sh
	./xovi/appload-apps/switch-to-android/build.sh
	./scripts/build-kernel.sh
	./scripts/build-target.sh
	./scripts/build-android.sh
	./scripts/prepare-runtime.sh
	./scripts/build-host-payload.sh
	$(MAKE) verify-build

splash-assets:
	./scripts/build-splash-assets.sh

xovi-assets:
	./xovi/appload-apps/switch-to-android/build.sh
	./scripts/build-stock-menu.sh

configure:
	RM_TARGET="$(RM_TARGET)" bash -eu -c 'source config/target.env; cmake -S . -B "$(BUILD_DIR)" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DRM_ANDROID_DISPLAY_WIDTH="$$RM_ANDROID_WIDTH" -DRM_ANDROID_DISPLAY_HEIGHT="$$RM_ANDROID_HEIGHT" -DRM_ANDROID_DISPLAY_DPI="$$RM_ANDROID_DPI" -DRM_ANDROID_PANEL_BUFFER_WIDTH="$$RM_PANEL_BUFFER_WIDTH" -DRM_ANDROID_DEFAULT_SCAN_LANES="$$RM_ANDROID_CPU_RENDER_LANES" -DRM_ANDROID_DEVICE_FAMILY="$$RM_DEVICE_FAMILY"'

build: configure
	cmake --build "$(BUILD_DIR)" --parallel

test: build
	ctest --test-dir "$(BUILD_DIR)" --output-on-failure

verify:
	./scripts/verify-assets.sh
	./scripts/lint-shell.sh
	PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s deployment/tests -p 'test_*.py'

verify-source:
	./scripts/verify-public-source.sh

verify-build: test verify verify-source
	./scripts/verify-build.sh

clean:
	cmake --build "$(BUILD_DIR)" --target clean
