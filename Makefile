BLOOD ?= $(HOME)/.blood/bin/blood
PREFIX ?= $(HOME)/.local/bin
SHARE_DIR ?= $(HOME)/.local/share/hydraulics

.PHONY: check typecheck lint test build install clean

typecheck:
	"$(BLOOD)" check --all-errors

lint:
	"$(BLOOD)" lint

test:
	"$(BLOOD)" test

check: typecheck lint test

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
	rm -f build/hydraulics
