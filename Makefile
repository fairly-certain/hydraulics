BLOOD ?= $(HOME)/.blood/bin/blood
PREFIX ?= $(HOME)/.local/bin
SHARE_DIR ?= $(HOME)/.local/share/hydraulics

.DEFAULT_GOAL := typecheck
.PHONY: check check-contracts test-c test-hyd1 test-java test-bench typecheck lint test build install clean

check-contracts:
	python3 scripts/check-contracts.py

test-c:
	mkdir -p build
	@if [ "$$(uname -s)" = "Linux" ]; then \
		gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	else \
		cc -std=c11 -Wall -Wextra -Werror -Ipkg/media_native/c pkg/media_native/c/tests/test_wl_csd.c pkg/media_native/c/hydraulics_wl_csd.c -o build/test_wl_csd; \
	fi
	./build/test_wl_csd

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
	mkdir -p "$(PREFIX)" "$(SHARE_DIR)"
	install -m 755 build/hydraulics "$(PREFIX)/hydraulics"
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
	@if [ -f upstream/prebuilt/scrcpy-server-v5.2 ]; then \
		install -m 644 upstream/prebuilt/scrcpy-server-v5.2 "$(SHARE_DIR)/scrcpy-server"; \
	fi
	@if [ -f build/android/hydraulics-server.jar ]; then \
		install -m 644 build/android/hydraulics-server.jar "$(SHARE_DIR)/hydraulics-server.jar"; \
	fi

clean:
	rm -f build/hydraulics build/test_wl_csd build/test_hyd_hyd1
