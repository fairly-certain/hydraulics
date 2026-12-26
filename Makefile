BLOOD ?= $(HOME)/.blood/bin/blood
PREFIX ?= $(HOME)/.local/bin
SHARE_DIR ?= $(HOME)/.local/share/hydraulics
SERVER_JAR ?= build/android/hydraulics-server.jar

.DEFAULT_GOAL := typecheck
.PHONY: check check-contracts test-c test-wl-csd test-png-encode test-hyd1 test-java test-bench typecheck lint test build install clean

check-contracts:
	python3 scripts/check-contracts.py

test-wl-csd:
	mkdir -p build
	@if [ "$$(uname -s)" = "Linux" ]; then \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	else \
		cc -std=c11 -Wall -Wextra -Werror -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	fi
	./build/test_wl_csd

test-png-encode:
	mkdir -p build
	@set -e; \
	if [ "$$(uname -s)" = "Linux" ]; then \
		extra_inc=""; \
		if [ ! -f /usr/include/libavcodec/avcodec.h ] && [ -d pkg/media_native/c/sysroot_inc ]; then \
			extra_inc="-Ipkg/media_native/c/sysroot_inc"; \
		fi; \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -Ipkg/media_native/c $$extra_inc pkg/media_native/c/tests/test_png_encode.c pkg/media_native/c/hydraulics_io.c -ldl -o build/test_png_encode; \
	else \
		extra_inc=""; \
		if [ -d /opt/homebrew/include ]; then extra_inc="$$extra_inc -I/opt/homebrew/include"; fi; \
		if [ -d /usr/local/include ]; then extra_inc="$$extra_inc -I/usr/local/include"; fi; \
		cc -std=c11 -Wall -Wextra -Werror -pthread -Ipkg/media_native/c $$extra_inc pkg/media_native/c/tests/test_png_encode.c pkg/media_native/c/hydraulics_io.c -o build/test_png_encode; \
	fi
	./build/test_png_encode

test-c: test-wl-csd test-png-encode

test-hyd1:
	mkdir -p build
	@if [ "$$(uname -s)" = "Linux" ]; then \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -pthread \
			-Iandroid/server/c \
			android/server/c/tests/test_hyd_hyd1.c \
			android/server/c/hyd_hyd1.c \
			android/server/c/hyd_android_sys.c \
			-o build/test_hyd_hyd1; \
	else \
		cc -std=c11 -Wall -Wextra -Werror -pthread \
			-Iandroid/server/c \
			android/server/c/tests/test_hyd_hyd1.c \
			android/server/c/hyd_hyd1.c \
			android/server/c/hyd_android_sys.c \
			-o build/test_hyd_hyd1; \
	fi
	./build/test_hyd_hyd1

test-bench:
	python3 harness/benchmarks/test_bench_v2_rpc.py

test-java:
	@if javac -version >/dev/null 2>&1 && java -version >/dev/null 2>&1; then \
		tmp_dir="$$(mktemp -d)"; \
		trap 'rm -rf "$$tmp_dir"' EXIT; \
		javac -Xlint:all -Werror -d "$$tmp_dir" \
			android/java-shim/src/com/hydraulics/server/ShimLogic.java \
			android/java-shim/tests/ShimUnitTests.java && \
		java -cp "$$tmp_dir" ShimUnitTests; \
	else \
		echo "[test-java] skipping: javac/java not available"; \
	fi

typecheck:
	"$(BLOOD)" check --all-errors

lint:
	"$(BLOOD)" lint

test:
	"$(BLOOD)" test

check: check-contracts test-c test-hyd1 test-java test-bench typecheck lint test

build:
	mkdir -p build
	"$(BLOOD)" build --release --opt 3 --lto thin hydraulics.main -o build/hydraulics

install: build
	@if [ ! -f "$(SERVER_JAR)" ]; then \
		sdk_root="$${ANDROID_HOME:-$${ANDROID_SDK_ROOT:-$$HOME/Android/Sdk}}"; \
		has_platform=0; has_d8=0; has_zipalign=0; has_ndk=0; \
		for f in "$$sdk_root"/platforms/android-*/android.jar; do [ -f "$$f" ] && has_platform=1 && break; done; \
		for f in "$$sdk_root"/build-tools/*/d8; do [ -x "$$f" ] && has_d8=1 && break; done; \
		for f in "$$sdk_root"/build-tools/*/zipalign; do [ -x "$$f" ] && has_zipalign=1 && break; done; \
		if [ -n "$${ANDROID_NDK_HOME:-}" ] && [ -d "$${ANDROID_NDK_HOME}" ]; then has_ndk=1; fi; \
		for d in "$$sdk_root"/ndk/*; do [ -d "$$d" ] && has_ndk=1 && break; done; \
		if [ "$(SERVER_JAR)" = "build/android/hydraulics-server.jar" ] && command -v javac >/dev/null 2>&1 && command -v zip >/dev/null 2>&1 && [ "$$has_platform" -eq 1 ] && [ "$$has_d8" -eq 1 ] && [ "$$has_zipalign" -eq 1 ] && [ "$$has_ndk" -eq 1 ]; then \
			echo "[install] Building $(SERVER_JAR) via ./scripts/build-android-server.sh..."; \
			./scripts/build-android-server.sh; \
		else \
			echo "missing $(SERVER_JAR): run ./scripts/build-android-server.sh (requires JDK 17+, Android SDK platform-35/build-tools 35.0.0, NDK 29) or pass SERVER_JAR=/path/to/hydraulics-server.jar" >&2; \
			exit 1; \
		fi; \
	fi
	@if [ ! -f "$(SERVER_JAR)" ]; then \
		echo "missing $(SERVER_JAR): run ./scripts/build-android-server.sh (requires JDK 17+, Android SDK platform-35/build-tools 35.0.0, NDK 29) or pass SERVER_JAR=/path/to/hydraulics-server.jar" >&2; \
		exit 1; \
	fi
	mkdir -p "$(PREFIX)" "$(SHARE_DIR)"
	install -m 755 build/hydraulics "$(PREFIX)/hydraulics"
	install -m 644 "$(SERVER_JAR)" "$(SHARE_DIR)/hydraulics-server.jar"
	@if [ -f docs/assets/icon.png ]; then \
		install -m 644 docs/assets/icon.png "$(SHARE_DIR)/icon.png"; \
	fi
	@if [ "$$(uname -s)" = "Linux" ]; then \
		mkdir -p "$(HOME)/.local/share/icons/hicolor/scalable/apps" "$(HOME)/.local/share/icons/hicolor/256x256/apps" "$(HOME)/.local/share/applications"; \
		if [ -f docs/assets/icon.svg ]; then \
			install -m 644 docs/assets/icon.svg "$(HOME)/.local/share/icons/hicolor/scalable/apps/hydraulics.svg"; \
		fi; \
		if [ -f docs/assets/icon.png ]; then \
			install -m 644 docs/assets/icon.png "$(HOME)/.local/share/icons/hicolor/256x256/apps/hydraulics.png"; \
		fi; \
		printf '[Desktop Entry]\nType=Application\nName=Hydraulics\nComment=Low-latency Android screen mirroring\nExec=%s/hydraulics\nIcon=hydraulics\nStartupWMClass=hydraulics\nCategories=Utility;\nNoDisplay=true\n' "$(PREFIX)" > "$(HOME)/.local/share/applications/hydraulics.desktop"; \
	fi

clean:
	rm -f build/hydraulics build/test_wl_csd build/test_png_encode build/test_hyd_hyd1
