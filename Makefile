SHELL := /usr/bin/env bash
.SHELLFLAGS := -euo pipefail -c

BLOOD ?= $(HOME)/.blood/bin/blood
BLOOD_CC ?=
BLOOD_CPU ?=
BLOOD_JOBS ?=
BLOOD_THREADS ?=
BLOOD_OPT ?= 2
BLOOD_LTO ?= off
BLOOD_DIST_LTO ?= thin
BASE ?= origin/main
PLAN ?= 0
STAMP_DIR := build/stamps
LLVM_PROFDATA ?=
PREFIX ?= $(HOME)/.local/bin
SHARE_DIR ?= $(HOME)/.local/share/hydraulics
SERVER_JAR ?= build/android/hydraulics-server.jar

BLOOD_BUILD_ENV := $(strip $(if $(BLOOD_CC),BLOOD_CC="$(BLOOD_CC)",) $(if $(BLOOD_CPU),BLOOD_CPU="$(BLOOD_CPU)",) $(if $(BLOOD_JOBS),BLOOD_JOBS="$(BLOOD_JOBS)",) $(if $(BLOOD_THREADS),BLOOD_THREADS="$(BLOOD_THREADS)",))

NON_BLOOD_STAMPS := \
	$(STAMP_DIR)/check-contracts.stamp \
	$(STAMP_DIR)/test-wl-csd.stamp \
	$(STAMP_DIR)/test-png-encode.stamp \
	$(STAMP_DIR)/test-vk-video-parse.stamp \
	$(STAMP_DIR)/test-macos-metal.stamp \
	$(STAMP_DIR)/test-macos-audio.stamp \
	$(STAMP_DIR)/test-hyd1.stamp \
	$(STAMP_DIR)/test-java.stamp \
	$(STAMP_DIR)/test-bench.stamp

.DEFAULT_GOAL := typecheck
.PHONY: \
	FORCE \
	hygiene test-scripts fast smoke typecheck lint test test-release check check-non-blood \
	check-contracts test-c test-wl-csd test-png-encode test-vk-video-parse test-vk-live \
	test-macos-metal test-macos-audio test-hyd1 test-java test-bench \
	build-dev build build-dist pgo-build build-pgo install \
	daemon-start daemon-stop daemon-status pre-push clean

FORCE:

hygiene:
	python3 scripts/check-dev-hygiene.py

test-scripts:
	bash scripts/test-check-tier.sh && python3 scripts/check-dev-hygiene.py --self-test

fast:
	BLOOD="$(BLOOD)" BASE="$(BASE)" PLAN="$(PLAN)" bash scripts/check-tier.sh fast

smoke:
	BLOOD="$(BLOOD)" BASE="$(BASE)" PLAN="$(PLAN)" bash scripts/check-tier.sh smoke

typecheck:
	"$(BLOOD)" check --all-errors

lint:
	"$(BLOOD)" lint

test:
	"$(BLOOD)" test --dev

test-release:
	"$(BLOOD)" test --release --skip-tag sim
	"$(BLOOD)" test --dev --tag sim

check: hygiene typecheck lint test-scripts check-non-blood test

check-non-blood: $(NON_BLOOD_STAMPS)

check-contracts: $(STAMP_DIR)/check-contracts.stamp
test-wl-csd: $(STAMP_DIR)/test-wl-csd.stamp
test-png-encode: $(STAMP_DIR)/test-png-encode.stamp
test-vk-video-parse: $(STAMP_DIR)/test-vk-video-parse.stamp
test-macos-metal: $(STAMP_DIR)/test-macos-metal.stamp
test-macos-audio: $(STAMP_DIR)/test-macos-audio.stamp
test-c: $(STAMP_DIR)/test-wl-csd.stamp $(STAMP_DIR)/test-png-encode.stamp $(STAMP_DIR)/test-vk-video-parse.stamp $(STAMP_DIR)/test-macos-metal.stamp $(STAMP_DIR)/test-macos-audio.stamp
test-hyd1: $(STAMP_DIR)/test-hyd1.stamp
test-java: $(STAMP_DIR)/test-java.stamp
test-bench: $(STAMP_DIR)/test-bench.stamp

$(STAMP_DIR)/check-contracts.stamp: FORCE
	@set -euo pipefail; \
	python3 scripts/check-contracts.py --stamp "$@"

$(STAMP_DIR)/test-wl-csd.stamp: \
		pkg/media_native/c/tests/test_wl_csd.c \
		pkg/media_native/c/hydraulics_wl_csd.c \
		pkg/media_native/c/hydraulics_wl_csd.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" = "Linux" ]; then \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	else \
		cc -std=c11 -Wall -Wextra -Werror -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	fi; \
	./build/test_wl_csd; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-png-encode.stamp: \
		pkg/media_native/c/tests/test_png_encode.c \
		pkg/media_native/c/hydraulics_io.c \
		pkg/media_native/c/hydraulics_io.h \
		pkg/media_native/c/hydraulics_abi.h \
		pkg/media_native/c/hydraulics_vk_wl.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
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
	fi; \
	./build/test_png_encode; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-vk-video-parse.stamp: \
		pkg/media_native/c/tests/test_vk_video_parse.c \
		pkg/media_native/c/hydraulics_vk_video.c \
		pkg/media_native/c/hydraulics_vk_video.h \
		pkg/media_native/c/hydraulics_abi.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" = "Linux" ]; then \
		extra_inc=""; \
		if [ ! -f /usr/include/vulkan/vulkan.h ] && [ -d pkg/media_native/c/sysroot_inc ]; then \
			extra_inc="-Ipkg/media_native/c/sysroot_inc"; \
		fi; \
		gcc -std=c11 -D_GNU_SOURCE -DHYD_STANDALONE_PARSER -Wall -Wextra -Werror -fsanitize=address,undefined \
			-Ipkg/media_native/c $$extra_inc \
			pkg/media_native/c/tests/test_vk_video_parse.c \
			pkg/media_native/c/hydraulics_vk_video.c \
			-o build/test_vk_video_parse; \
		./build/test_vk_video_parse; \
	else \
		cc -std=c11 -Wall -Wextra -Werror -fsyntax-only \
			-Ipkg/media_native/c pkg/media_native/c/hydraulics_vk_video.c; \
	fi; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

test-vk-live:
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" != "Linux" ]; then \
		echo "[test-vk-live] skipping: Linux-only Vulkan Video target"; \
		exit 0; \
	fi; \
	extra_inc=""; \
	if [ ! -f /usr/include/vulkan/vulkan.h ] && [ -d pkg/media_native/c/sysroot_inc ]; then \
		extra_inc="-Ipkg/media_native/c/sysroot_inc"; \
	fi; \
	if [ ! -f /usr/include/libavcodec/avcodec.h ] && [ -d pkg/media_native/c/sysroot_inc ]; then \
		extra_inc="$$extra_inc -Ipkg/media_native/c/sysroot_inc"; \
	fi; \
	gcc -std=c11 -D_GNU_SOURCE -DHYD_TEST_VK_SHARED -Wall -Wextra -Werror -pthread \
		-Ipkg/media_native/c -Ipkg/media_native/c/protocols $$extra_inc \
		pkg/media_native/c/tests/test_vk_video_parse.c \
		pkg/media_native/c/hydraulics_vk_video.c \
		pkg/media_native/c/hydraulics_vk_wl.c \
		pkg/media_native/c/hydraulics_wl_csd.c \
		pkg/media_native/c/protocols/xdg-shell-protocol.c \
		pkg/media_native/c/protocols/xdg-activation-v1-protocol.c \
		pkg/media_native/c/protocols/viewporter-protocol.c \
		pkg/media_native/c/protocols/fractional-scale-v1-protocol.c \
		pkg/media_native/c/protocols/relative-pointer-unstable-v1-protocol.c \
		pkg/media_native/c/protocols/pointer-constraints-unstable-v1-protocol.c \
		-lwayland-client -lxkbcommon -ldl -lm \
		-o build/test_vk_live; \
	layer_path=""; \
	has_layer=0; \
	for d in $${VK_ADD_LAYER_PATH:-} $${VK_LAYER_PATH:-} /etc/vulkan/explicit_layer.d /usr/share/vulkan/explicit_layer.d; do \
		[ -n "$$d" ] || continue; \
		for f in "$$d"/*.json; do \
			[ -f "$$f" ] || continue; \
			if grep -q '"VK_LAYER_KHRONOS_validation"' "$$f" 2>/dev/null; then \
				has_layer=1; \
				break 2; \
			fi; \
		done; \
	done; \
	if [ "$$has_layer" -eq 0 ]; then \
		so_path="$${VK_VALIDATION_LAYER_SO:-}"; \
		if [ -z "$$so_path" ]; then \
			for cand in /usr/lib/*/libVkLayer_khronos_validation.so "$$HOME/.local/share/Steam/steamrt64/libVkLayer_khronos_validation.so"; do \
				if [ -f "$$cand" ]; then \
					so_path="$$cand"; \
					break; \
				fi; \
			done; \
		fi; \
		if [ -n "$$so_path" ] && [ -f "$$so_path" ]; then \
			mkdir -p build/vk-layers; \
			printf '{\n  "file_format_version": "1.2.0",\n  "layer": {\n    "name": "VK_LAYER_KHRONOS_validation",\n    "type": "GLOBAL",\n    "library_path": "%s",\n    "api_version": "1.3.280",\n    "implementation_version": "1",\n    "description": "Khronos Validation Layer"\n  }\n}\n' "$$so_path" > build/vk-layers/VkLayer_khronos_validation.json; \
			layer_path="$(CURDIR)/build/vk-layers"; \
			echo "[test-vk-live] using validation layer SO: $$so_path"; \
		else \
			echo "[test-vk-live] error: VK_LAYER_KHRONOS_validation manifest/library not found" >&2; \
			exit 1; \
		fi; \
	fi; \
	if [ -n "$$layer_path" ]; then \
		VK_ADD_LAYER_PATH="$$layer_path" HYD_VK_REQUIRE_VALIDATION=1 ./build/test_vk_live; \
	else \
		HYD_VK_REQUIRE_VALIDATION=1 ./build/test_vk_live; \
	fi

$(STAMP_DIR)/test-macos-audio.stamp: \
		pkg/media_native/c/tests/test_macos_audio.c \
		pkg/media_native/c/hydraulics_audio.c \
		pkg/media_native/c/hydraulics_audio.h \
		pkg/media_native/c/hydraulics_abi.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" = "Darwin" ]; then \
		extra_inc=""; \
		if [ -d /opt/homebrew/include ]; then extra_inc="$$extra_inc -I/opt/homebrew/include"; fi; \
		if [ -d /usr/local/include ]; then extra_inc="$$extra_inc -I/usr/local/include"; fi; \
		clang -std=c11 -Wall -Wextra -Werror -Ipkg/media_native/c $$extra_inc \
			pkg/media_native/c/tests/test_macos_audio.c \
			pkg/media_native/c/hydraulics_audio.c \
			-framework AudioToolbox -framework CoreAudio -lm \
			-o build/test_macos_audio; \
		./build/test_macos_audio; \
	else \
		extra_inc=""; \
		if [ ! -f /usr/include/libavcodec/avcodec.h ] && [ -d pkg/media_native/c/sysroot_inc ]; then \
			extra_inc="-Ipkg/media_native/c/sysroot_inc"; \
		fi; \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsyntax-only \
			-Ipkg/media_native/c -I/usr/include/pipewire-0.3 -I/usr/include/spa-0.2 $$extra_inc \
			pkg/media_native/c/hydraulics_audio.c pkg/media_native/c/tests/test_macos_audio.c; \
	fi; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-macos-metal.stamp: \
		pkg/media_native/c/tests/test_macos_metal.m \
		pkg/media_native/c/hydraulics_macos_metal.m \
		pkg/media_native/c/hydraulics_macos_metal.h \
		pkg/media_native/c/hydraulics_macos_metal_stub.c \
		pkg/media_native/c/hydraulics_abi.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" = "Darwin" ]; then \
		clang -std=c11 -DHYD_TESTING -Wall -Wextra -Werror -Ipkg/media_native/c \
			pkg/media_native/c/tests/test_macos_metal.m \
			pkg/media_native/c/hydraulics_macos_metal.m \
			-framework Cocoa -framework Metal -framework QuartzCore \
			-framework VideoToolbox -framework CoreMedia -framework CoreVideo \
			-framework IOSurface \
			-o build/test_macos_metal; \
		./build/test_macos_metal; \
	else \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsyntax-only \
			-Ipkg/media_native/c pkg/media_native/c/hydraulics_macos_metal_stub.c; \
	fi; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-hyd1.stamp: \
		android/server/c/tests/test_hyd_hyd1.c \
		android/server/c/hyd_hyd1.c \
		android/server/c/hyd_hyd1.h \
		android/server/c/hyd_android_sys.c \
		android/server/c/hyd_android_sys.h \
		Makefile
	@set -euo pipefail; \
	mkdir -p build; \
	if [ "$$(uname -s)" = "Linux" ]; then \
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
	fi; \
	./build/test_hyd_hyd1; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-bench.stamp: \
		harness/benchmarks/test_bench_v2_rpc.py \
		harness/benchmarks/bench_v2_rpc.py \
		Makefile
	@set -euo pipefail; \
	python3 harness/benchmarks/test_bench_v2_rpc.py; \
	mkdir -p "$(STAMP_DIR)" && touch "$@"

$(STAMP_DIR)/test-java.stamp: \
		android/java-shim/src/com/hydraulics/server/ShimLogic.java \
		android/java-shim/tests/ShimUnitTests.java \
		Makefile
	@set -euo pipefail; \
	if javac -version >/dev/null 2>&1 && java -version >/dev/null 2>&1; then \
		tmp_dir="$$(mktemp -d)"; \
		trap 'rm -rf "$$tmp_dir"' EXIT; \
		javac -Xlint:all -Werror -d "$$tmp_dir" \
			android/java-shim/src/com/hydraulics/server/ShimLogic.java \
			android/java-shim/tests/ShimUnitTests.java; \
		if command -v timeout >/dev/null 2>&1; then \
			timeout 60 java -cp "$$tmp_dir" ShimUnitTests; \
		elif command -v gtimeout >/dev/null 2>&1; then \
			gtimeout 60 java -cp "$$tmp_dir" ShimUnitTests; \
		else \
			python3 -c 'import subprocess, sys; sys.exit(subprocess.run(sys.argv[1:], timeout=60).returncode)' java -cp "$$tmp_dir" ShimUnitTests; \
		fi; \
		mkdir -p "$(STAMP_DIR)" && touch "$@"; \
	else \
		echo "[test-java] skipping: javac/java not available"; \
	fi

build-dev:
	mkdir -p build
	$(if $(BLOOD_BUILD_ENV),$(BLOOD_BUILD_ENV) ,)"$(BLOOD)" build --dev hydraulics.main -o build/hydraulics

build:
	mkdir -p build
	$(if $(BLOOD_BUILD_ENV),$(BLOOD_BUILD_ENV) ,)"$(BLOOD)" build --release --opt "$(BLOOD_OPT)" --lto "$(BLOOD_LTO)" hydraulics.main -o build/hydraulics

build-dist:
	mkdir -p build
	$(if $(BLOOD_BUILD_ENV),$(BLOOD_BUILD_ENV) ,)"$(BLOOD)" build --release --opt 3 --lto thin hydraulics.main -o build/hydraulics

build-pgo: pgo-build

pgo-build:
	@set -euo pipefail; \
	mkdir -p build; \
	pgo_dir=""; \
	pgo_gen=""; \
	profraw_dir=""; \
	run_dir=""; \
	home_dir=""; \
	mux_pid_file=""; \
	cleaned_up=0; \
	run_train_env() { \
		env \
			-u ADB \
			-u ADB_SERVER_SOCKET \
			-u ANDROID_ADB_SERVER_SOCKET \
			-u ANDROID_ADB_SERVER_PORT \
			-u ANDROID_ADB_SERVER_ADDRESS \
			-u ANDROID_SERIAL \
			-u ADB_VENDOR_KEYS \
			-u HYDRAULICS_MUX_SOCKET \
			-u HYDRAULICS_NO_MUX \
			-u HYDRAULICS_SERVER_JAR \
			-u HYDRAULICS_SERVER_PATH \
			-u HYDRAULICS_SHARE_DIR \
			-u HYDRAULICS_SESSION_PEER \
			-u HYDRAULICS_SKIP_PUSH \
			-u HYDRAULICS_FORCE_PUSH \
			-u SCRCPY_SERVER_PATH \
			-u SSH_AUTH_SOCK \
			-u DISPLAY \
			-u WAYLAND_DISPLAY \
			-u XDG_DATA_HOME \
			-u XDG_CONFIG_HOME \
			-u XDG_ACTIVATION_TOKEN \
			-u DESKTOP_STARTUP_ID \
			HOME="$$home_dir" \
			XDG_RUNTIME_DIR="$$run_dir" \
			XDG_CACHE_HOME="$$home_dir/.cache" \
			ADB_SERVER_SOCKET="tcp:127.0.0.1:1" \
			LLVM_PROFILE_FILE="$$profraw_dir/hyd-%p-%m.profraw" \
			"$$@"; \
	}; \
	stop_and_reap_mux() { \
		stop_rc=0; \
		pid=""; \
		if [ -n "$$mux_pid_file" ] && [ -f "$$mux_pid_file" ]; then \
			pid="$$(tr -d ' \t\r\n' <"$$mux_pid_file" 2>/dev/null || true)"; \
		fi; \
		if [ -z "$$pid" ] && [ -n "$$pgo_gen" ] && [ -x "$$pgo_gen" ] && [ -n "$$run_dir" ] && [ -S "$$run_dir/mux.sock" ]; then \
			st_json="$$(run_train_env "$$pgo_gen" mux status --socket "$$run_dir/mux.sock" --json 2>/dev/null || true)"; \
			if [ -n "$$st_json" ]; then \
				pid="$$(python3 -c 'import json, sys; d = json.loads(sys.argv[1]); p = d.get("pid", 0); print(p if isinstance(p, int) and p > 0 else "")' "$$st_json" 2>/dev/null || true)"; \
			fi; \
		fi; \
		if [ -n "$$pgo_gen" ] && [ -x "$$pgo_gen" ] && [ -n "$$run_dir" ] && [ -S "$$run_dir/mux.sock" ]; then \
			if ! run_train_env "$$pgo_gen" mux stop --socket "$$run_dir/mux.sock" >/dev/null 2>&1; then \
				stop_rc=1; \
				echo "[pgo-build] warn: mux stop failed for $$run_dir/mux.sock" >&2; \
			fi; \
		fi; \
		if [ -n "$$pid" ]; then \
			i=0; \
			while kill -0 "$$pid" 2>/dev/null && [ "$$i" -lt 40 ]; do \
				sleep 0.05; \
				i=$$((i + 1)); \
			done; \
			if kill -0 "$$pid" 2>/dev/null; then \
				echo "[pgo-build] warn: detached mux pid $$pid still running after stop; sending SIGTERM" >&2; \
				kill -TERM "$$pid" 2>/dev/null || true; \
				i=0; \
				while kill -0 "$$pid" 2>/dev/null && [ "$$i" -lt 20 ]; do \
					sleep 0.05; \
					i=$$((i + 1)); \
				done; \
				if kill -0 "$$pid" 2>/dev/null; then \
					echo "[pgo-build] warn: detached mux pid $$pid ignored SIGTERM; sending SIGKILL" >&2; \
					if ! kill -KILL "$$pid" 2>/dev/null; then \
						stop_rc=1; \
					fi; \
					i=0; \
					while kill -0 "$$pid" 2>/dev/null && [ "$$i" -lt 20 ]; do \
						sleep 0.05; \
						i=$$((i + 1)); \
					done; \
					if kill -0 "$$pid" 2>/dev/null; then \
						echo "[pgo-build] error: detached mux pid $$pid still alive after SIGKILL" >&2; \
						stop_rc=1; \
						return "$$stop_rc"; \
					fi; \
				fi; \
			fi; \
		fi; \
		if [ -n "$$mux_pid_file" ] && [ -f "$$mux_pid_file" ]; then \
			rm -f "$$mux_pid_file"; \
		fi; \
		return "$$stop_rc"; \
	}; \
	cleanup() { \
		if [ "$$cleaned_up" -eq 1 ]; then \
			return; \
		fi; \
		cleaned_up=1; \
		if stop_and_reap_mux; then \
			if [ -n "$$pgo_dir" ] && [ -d "$$pgo_dir" ]; then \
				rm -rf "$$pgo_dir"; \
			fi; \
		else \
			echo "[pgo-build] error: mux cleanup failed; preserving $$pgo_dir for inspection" >&2; \
		fi; \
	}; \
	on_signal() { \
		sig="$$1"; \
		cleanup; \
		trap - "$$sig" EXIT; \
		kill -"$$sig" "$$$$"; \
	}; \
	trap cleanup EXIT; \
	trap 'on_signal HUP' HUP; \
	trap 'on_signal INT' INT; \
	trap 'on_signal TERM' TERM; \
	pgo_dir="$$(mktemp -d)"; \
	pgo_gen="$$pgo_dir/hydraulics"; \
	profraw_dir="$$pgo_dir/profraw"; \
	run_dir="$$pgo_dir/run"; \
	home_dir="$$pgo_dir/home"; \
	mux_pid_file="$$pgo_dir/mux.pid"; \
	mkdir -p "$$profraw_dir" "$$run_dir" "$$home_dir"; \
	chmod 700 "$$run_dir"; \
	cc_bin=""; \
	req_cc="$(if $(BLOOD_CC),$(BLOOD_CC),$${BLOOD_CC:-})"; \
	if [ -n "$$req_cc" ]; then \
		if [ -x "$$req_cc" ]; then \
			cc_bin="$$req_cc"; \
		elif found="$$(command -v "$$req_cc" 2>/dev/null)"; then \
			cc_bin="$$found"; \
		else \
			echo "[pgo-build] error: BLOOD_CC='$$req_cc' is not executable or not found on PATH" >&2; \
			exit 1; \
		fi; \
	else \
		for cand in clang-25 clang-24 clang-23 clang-22 clang-21 clang-20 clang-19 clang-18 clang-17 clang-16 clang; do \
			if found="$$(command -v "$$cand" 2>/dev/null)"; then \
				cc_bin="$$found"; \
				break; \
			fi; \
		done; \
		if [ -z "$$cc_bin" ]; then \
			echo "[pgo-build] error: no clang compiler found on PATH; install clang 16+ or set BLOOD_CC" >&2; \
			exit 1; \
		fi; \
	fi; \
	cc_ver="$$( "$$cc_bin" --version 2>/dev/null | head -n 1 || true )"; \
	cc_major="$$(printf '%s\n' "$$cc_ver" | sed -n 's/.*clang version \([0-9][0-9]*\)\..*/\1/p')"; \
	profdata=""; \
	if [ -n "$(LLVM_PROFDATA)" ]; then \
		if [ -x "$(LLVM_PROFDATA)" ]; then \
			profdata="$(LLVM_PROFDATA)"; \
		elif command -v "$(LLVM_PROFDATA)" >/dev/null 2>&1; then \
			profdata="$$(command -v "$(LLVM_PROFDATA)")"; \
		else \
			echo "[pgo-build] error: LLVM_PROFDATA='$(LLVM_PROFDATA)' is not executable or not found on PATH" >&2; \
			exit 1; \
		fi; \
	else \
		if [ -n "$$cc_major" ]; then \
			if found="$$(command -v "llvm-profdata-$$cc_major" 2>/dev/null)"; then \
				profdata="$$found"; \
			fi; \
		fi; \
		if [ -z "$$profdata" ] && [ "$$(uname -s)" = "Darwin" ]; then \
			cand="$$(xcrun -f llvm-profdata 2>/dev/null || true)"; \
			if [ -n "$$cand" ] && [ -x "$$cand" ]; then \
				profdata="$$cand"; \
			fi; \
		fi; \
		if [ -z "$$profdata" ]; then \
			if found="$$(command -v llvm-profdata 2>/dev/null)"; then \
				profdata="$$found"; \
			else \
				for cand in llvm-profdata-25 llvm-profdata-24 llvm-profdata-23 llvm-profdata-22 llvm-profdata-21 llvm-profdata-20 llvm-profdata-19 llvm-profdata-18 llvm-profdata-17 llvm-profdata-16; do \
					if found="$$(command -v "$$cand" 2>/dev/null)"; then \
						profdata="$$found"; \
						break; \
					fi; \
				done; \
			fi; \
		fi; \
	fi; \
	if [ -z "$$profdata" ]; then \
		echo "[pgo-build] error: llvm-profdata not found for $$cc_bin; install llvm (provides llvm-profdata) or set LLVM_PROFDATA=/path/to/llvm-profdata" >&2; \
		exit 1; \
	fi; \
	echo "[pgo-build] Stage 1: building instrumented binary with $$cc_bin and $$profdata"; \
	$(if $(BLOOD_BUILD_ENV),$(BLOOD_BUILD_ENV) ,)BLOOD_CC="$$cc_bin" "$(BLOOD)" build --release --opt 3 --lto "$(BLOOD_DIST_LTO)" --pgo "generate=$$profraw_dir" hydraulics.main -o "$$pgo_gen"; \
	echo "[pgo-build] Stage 2: running isolated offline PGO training workload"; \
	printf '%s\n' '{"steps":[{"op":"wait","mode":"idle","quiet_ms":150},{"op":"ui"},{"op":"semantic","action":"tap","selector":{"role":"button","text":"Continue"}},{"op":"semantic","action":"fill","selector":{"resource_id":"com.example.settings:id/search","enabled":true},"value":"display"},{"op":"key","key":"enter"},{"op":"shot","format":"webp","quality":80}]}' >"$$pgo_dir/valid-batch.json"; \
	printf '%s\n' '{"version":1,"name":"pgo_train_flow","steps":[{"op":"launch","package":"com.example.settings","force_stop":true},{"op":"wait_for","activity":"MainActivity","timeout_ms":3000},{"op":"wait_idle","quiet_ms":200},{"op":"fill","selector":{"resource_id":"com.example.settings:id/search","enabled":true},"value":"display","clear":true},{"op":"scroll_to","selector":{"text_contains":"Brightness","clickable":true},"direction":"down","max_scrolls":4},{"op":"tap","selector":{"role":"button","text":"Display","index":0}},{"op":"long_press","selector":{"content_desc":"Night Light"},"duration_ms":750},{"op":"key","key":"enter"},{"op":"open","url":"https://example.com/settings/display"},{"op":"wait_for","selector":{"role":"heading","text":"Display"},"timeout_ms":2000},{"op":"assert_present","selector":{"resource_id":"com.example.settings:id/brightness_slider"},"timeout_ms":1500},{"op":"assert_gone","selector":{"role":"progress","text":"Loading"},"timeout_ms":1000}]}' >"$$pgo_dir/valid-flow.json"; \
	run_train_env "$$pgo_gen" --version >/dev/null; \
	run_train_env "$$pgo_gen" --help >/dev/null; \
	run_train_env "$$pgo_gen" version >/dev/null; \
	run_train_env "$$pgo_gen" sessions --json >"$$pgo_dir/sessions.json"; \
	set +e; \
	run_train_env "$$pgo_gen" doctor --json >"$$pgo_dir/doctor.json"; \
	doctor_rc=$$?; \
	set -e; \
	if [ "$$doctor_rc" -ne 0 ] && [ "$$doctor_rc" -ne 1 ]; then \
		echo "[pgo-build] error: doctor --json exited with unexpected status $$doctor_rc" >&2; \
		exit 1; \
	fi; \
	run_train_env "$$pgo_gen" --bench packet-header 20000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench control-msg 20000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench device-msg 20000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench orientation 50000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench adb-parse 5000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench adb-parse-spans 5000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench utf8-trunc 50000 >/dev/null; \
	run_train_env "$$pgo_gen" --bench audiobuf 20000 >/dev/null; \
	run_train_env "$$pgo_gen" mux start --socket "$$run_dir/mux.sock" --json >"$$pgo_dir/mux-start.json"; \
	python3 -c 'import json, sys; d = json.load(open(sys.argv[1])); p = d.get("pid", 0); assert d.get("ok") is True and isinstance(p, int) and p > 0, d; print(p)' "$$pgo_dir/mux-start.json" >"$$mux_pid_file"; \
	run_train_env "$$pgo_gen" mux status --socket "$$run_dir/mux.sock" --json >"$$pgo_dir/mux-status.json"; \
	set +e; \
	run_train_env "$$pgo_gen" batch --file "$$pgo_dir/valid-batch.json" --mux-socket "$$run_dir/mux.sock" --json >"$$pgo_dir/batch-valid.json" 2>/dev/null; \
	batch_valid_rc=$$?; \
	run_train_env "$$pgo_gen" replay --file "$$pgo_dir/valid-flow.json" --mux-socket "$$run_dir/mux.sock" --json >"$$pgo_dir/replay-valid.json" 2>/dev/null; \
	replay_valid_rc=$$?; \
	run_train_env "$$pgo_gen" batch --steps '[]' --json >"$$pgo_dir/batch-invalid.json" 2>/dev/null; \
	batch_invalid_rc=$$?; \
	run_train_env "$$pgo_gen" replay --flow '{"version":2,"steps":[{"op":"wait_idle"}]}' --json >"$$pgo_dir/replay-invalid.json" 2>/dev/null; \
	replay_invalid_rc=$$?; \
	set -e; \
	if [ "$$batch_valid_rc" -ne 1 ]; then \
		echo "[pgo-build] error: valid batch --file exited with $$batch_valid_rc (expected 1 pre-dispatch daemon_unavailable)" >&2; \
		exit 1; \
	fi; \
	if [ "$$replay_valid_rc" -ne 1 ]; then \
		echo "[pgo-build] error: valid replay --file exited with $$replay_valid_rc (expected 1 pre-dispatch daemon_unavailable)" >&2; \
		exit 1; \
	fi; \
	if [ "$$batch_invalid_rc" -ne 2 ]; then \
		echo "[pgo-build] error: batch --steps '[]' --json exited with $$batch_invalid_rc (expected 2)" >&2; \
		exit 1; \
	fi; \
	if [ "$$replay_invalid_rc" -ne 2 ]; then \
		echo "[pgo-build] error: replay invalid flow exited with $$replay_invalid_rc (expected 2)" >&2; \
		exit 1; \
	fi; \
	run_train_env "$$pgo_gen" mux stop --socket "$$run_dir/mux.sock" --json >"$$pgo_dir/mux-stop.json"; \
	mux_pid="$$(tr -d ' \t\r\n' <"$$mux_pid_file")"; \
	i=0; while ( [ -S "$$run_dir/mux.sock" ] || kill -0 "$$mux_pid" 2>/dev/null ) && [ "$$i" -lt 40 ]; do sleep 0.05; i=$$((i + 1)); done; \
	if kill -0 "$$mux_pid" 2>/dev/null; then \
		echo "[pgo-build] error: mux pid $$mux_pid remained alive after mux stop" >&2; \
		exit 1; \
	fi; \
	rm -f "$$mux_pid_file"; \
	python3 -c 'import json, pathlib, sys; d = pathlib.Path(sys.argv[1]); sessions = json.loads((d / "sessions.json").read_text()); assert isinstance(sessions, (list, dict)), sessions; doc = json.loads((d / "doctor.json").read_text()); assert doc.get("adb_endpoint") == "127.0.0.1:1" and doc.get("adb_reachable") is False, doc; st = json.loads((d / "mux-status.json").read_text()); assert st.get("ok") is True and st.get("running") is True, st; sp = json.loads((d / "mux-stop.json").read_text()); assert sp.get("ok") is True and sp.get("stopped") is True, sp; bv = json.loads((d / "batch-valid.json").read_text()); assert bv.get("ok") is False and bv.get("code") == "daemon_unavailable" and bv.get("dispatched") is False, bv; rv = json.loads((d / "replay-valid.json").read_text()); assert rv.get("ok") is False and rv.get("code") == "daemon_unavailable" and rv.get("dispatched") is False and rv.get("steps_total") == 12, rv; bi = json.loads((d / "batch-invalid.json").read_text()); assert bi.get("ok") is False and bi.get("code") == "invalid_config", bi; ri = json.loads((d / "replay-invalid.json").read_text()); assert ri.get("ok") is False and ri.get("code") == "invalid_config", ri' "$$pgo_dir"; \
	echo "[pgo-build] Stage 3: merging raw profiles"; \
	profraw_list="$$pgo_dir/profraw.list"; \
	find "$$profraw_dir" -maxdepth 2 -type f -name '*.profraw' -size +0c -print0 >"$$profraw_list"; \
	profraw_count="$$(tr -cd '\0' <"$$profraw_list" | wc -c | tr -d ' ')"; \
	if [ "$$profraw_count" -eq 0 ]; then \
		echo "[pgo-build] error: no non-empty .profraw files generated in $$profraw_dir" >&2; \
		exit 1; \
	fi; \
	xargs -0 "$$profdata" merge -output="$$pgo_dir/merged.profdata" <"$$profraw_list"; \
	if [ ! -s "$$pgo_dir/merged.profdata" ]; then \
		echo "[pgo-build] error: merged profile $$pgo_dir/merged.profdata is missing or empty" >&2; \
		exit 1; \
	fi; \
	echo "[pgo-build] Stage 4: building profile-guided binary build/hydraulics-pgo"; \
	$(if $(BLOOD_BUILD_ENV),$(BLOOD_BUILD_ENV) ,)BLOOD_CC="$$cc_bin" "$(BLOOD)" build --release --opt 3 --lto "$(BLOOD_DIST_LTO)" --pgo "use=$$pgo_dir/merged.profdata" hydraulics.main -o build/hydraulics-pgo; \
	./build/hydraulics-pgo --version >/dev/null; \
	bin_bytes="$$(wc -c <build/hydraulics-pgo | tr -d ' ')"; \
	echo "[pgo-build] built build/hydraulics-pgo ($${bin_bytes} bytes, $${profraw_count} profraw file(s))"

install: build-dist
	@set -euo pipefail; \
	if [ ! -f "$(SERVER_JAR)" ]; then \
		sdk_root="$${ANDROID_HOME:-$${ANDROID_SDK_ROOT:-$$HOME/Android/Sdk}}"; \
		has_platform=0; has_d8=0; has_zipalign=0; has_ndk=0; \
		for f in "$$sdk_root"/platforms/android-*/android.jar; do if [ -f "$$f" ]; then has_platform=1; break; fi; done; \
		for f in "$$sdk_root"/build-tools/*/d8; do if [ -x "$$f" ]; then has_d8=1; break; fi; done; \
		for f in "$$sdk_root"/build-tools/*/zipalign; do if [ -x "$$f" ]; then has_zipalign=1; break; fi; done; \
		if [ -n "$${ANDROID_NDK_HOME:-}" ] && [ -d "$${ANDROID_NDK_HOME}" ]; then has_ndk=1; fi; \
		for d in "$$sdk_root"/ndk/*; do if [ -d "$$d" ]; then has_ndk=1; break; fi; done; \
		if [ "$(SERVER_JAR)" = "build/android/hydraulics-server.jar" ] && command -v javac >/dev/null 2>&1 && command -v zip >/dev/null 2>&1 && [ "$$has_platform" -eq 1 ] && [ "$$has_d8" -eq 1 ] && [ "$$has_zipalign" -eq 1 ] && [ "$$has_ndk" -eq 1 ]; then \
			echo "[install] Building $(SERVER_JAR) via ./scripts/build-android-server.sh..."; \
			./scripts/build-android-server.sh; \
		else \
			echo "missing $(SERVER_JAR): run ./scripts/build-android-server.sh (requires JDK 17+, Android SDK platform-35/build-tools 35.0.0, NDK 29) or pass SERVER_JAR=/path/to/hydraulics-server.jar" >&2; \
			exit 1; \
		fi; \
	fi; \
	if [ ! -f "$(SERVER_JAR)" ]; then \
		echo "missing $(SERVER_JAR): run ./scripts/build-android-server.sh (requires JDK 17+, Android SDK platform-35/build-tools 35.0.0, NDK 29) or pass SERVER_JAR=/path/to/hydraulics-server.jar" >&2; \
		exit 1; \
	fi; \
	mkdir -p "$(PREFIX)" "$(SHARE_DIR)"; \
	install -m 755 build/hydraulics "$(PREFIX)/hydraulics"; \
	install -m 644 "$(SERVER_JAR)" "$(SHARE_DIR)/hydraulics-server.jar"; \
	if [ -f docs/assets/icon.png ]; then \
		install -m 644 docs/assets/icon.png "$(SHARE_DIR)/icon.png"; \
	fi; \
	if [ "$$(uname -s)" = "Linux" ]; then \
		mkdir -p "$(HOME)/.local/share/icons/hicolor/scalable/apps" "$(HOME)/.local/share/icons/hicolor/256x256/apps" "$(HOME)/.local/share/applications"; \
		if [ -f docs/assets/icon.svg ]; then \
			install -m 644 docs/assets/icon.svg "$(HOME)/.local/share/icons/hicolor/scalable/apps/hydraulics.svg"; \
		fi; \
		if [ -f docs/assets/icon.png ]; then \
			install -m 644 docs/assets/icon.png "$(HOME)/.local/share/icons/hicolor/256x256/apps/hydraulics.png"; \
		fi; \
		printf '[Desktop Entry]\nType=Application\nName=Hydraulics\nComment=Low-latency Android screen mirroring\nExec=%s/hydraulics\nIcon=hydraulics\nStartupWMClass=hydraulics\nCategories=Utility;\nNoDisplay=true\n' "$(PREFIX)" > "$(HOME)/.local/share/applications/hydraulics.desktop"; \
	fi

daemon-start:
	"$(BLOOD)" daemon start

daemon-stop:
	"$(BLOOD)" daemon stop

daemon-status:
	"$(BLOOD)" daemon status

pre-push: hygiene typecheck lint test-scripts check-non-blood test-release build-dist

clean:
	rm -f build/hydraulics build/hydraulics-pgo build/test_wl_csd build/test_png_encode build/test_vk_video_parse build/test_vk_live build/test_macos_metal build/test_macos_audio build/test_hyd_hyd1
	rm -rf "$(STAMP_DIR)"
