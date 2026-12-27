ANDROID_SDK_ROOT ?= $(if $(ANDROID_HOME),$(ANDROID_HOME),$(shell ls -d /nix/store/*-androidsdk/libexec/android-sdk 2>/dev/null | head -n 1))
JAVA_HOME ?= $(shell ls -d /nix/store/*-openjdk-21*/bin/javac 2>/dev/null | grep -v 'minimal\|headless' | head -n 1 | sed 's|/bin/javac$$||')
BUILD_TOOLS ?= $(shell ls -d $(ANDROID_SDK_ROOT)/build-tools/* 2>/dev/null | sort -V | tail -n 1)
D8_JAR ?= $(if $(wildcard $(BUILD_TOOLS)/lib/d8.jar),$(BUILD_TOOLS)/lib/d8.jar,$(BUILD_TOOLS)/d8.jar)
ANDROID_JAR ?= $(shell j="$$(ls -d $(ANDROID_SDK_ROOT)/platforms/android-*/android.jar 2>/dev/null | grep -vE 'beta|rc|preview' | sort -V | tail -n 1)"; [ -n "$$j" ] && printf '%s' "$$j" || ls -d $(ANDROID_SDK_ROOT)/platforms/android-*/android.jar 2>/dev/null | sort -V | tail -n 1)

BUILD_TYPE ?= release
USE_R8 ?= $(if $(filter release,$(BUILD_TYPE)),1,0)
ORONIX_MAIN_APK ?= ../../wmdroid/build/oronix.apk
EXPECTED_SIGNER_SHA256 ?=
WMDROID_DIR ?= ../../wmdroid

MUSL_CC ?= $(shell \
	if command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then command -v aarch64-linux-musl-gcc; \
	elif command -v aarch64-unknown-linux-musl-gcc >/dev/null 2>&1; then command -v aarch64-unknown-linux-musl-gcc; \
	elif [ -n "$$(ls -1 /nix/store/*-aarch64-unknown-linux-musl-gcc-wrapper-*/bin/aarch64-unknown-linux-musl-gcc 2>/dev/null | head -n 1)" ]; then ls -1 /nix/store/*-aarch64-unknown-linux-musl-gcc-wrapper-*/bin/aarch64-unknown-linux-musl-gcc 2>/dev/null | sort -V | tail -n 1; \
	elif [ "$$(uname -m)" = "aarch64" ] && command -v musl-gcc >/dev/null 2>&1; then command -v musl-gcc; \
	elif command -v zig >/dev/null 2>&1; then printf '%s' "zig cc -target aarch64-linux-musl"; \
	fi)
MUSL_STRIP ?= $(shell \
	cc_bin="$(firstword $(MUSL_CC))"; \
	cc_dir="$$(dirname "$$cc_bin" 2>/dev/null || true)"; \
	cand="$$(printf '%s' "$$cc_bin" | sed 's|-gcc$$|-strip|')"; \
	if [ -n "$$cand" ] && [ "$$cand" != "$$cc_bin" ] && [ -x "$$cand" ]; then printf '%s' "$$cand"; \
	elif [ -n "$$cc_dir" ] && [ -x "$$cc_dir/aarch64-unknown-linux-musl-strip" ]; then printf '%s' "$$cc_dir/aarch64-unknown-linux-musl-strip"; \
	elif [ -n "$$cc_dir" ] && [ -x "$$cc_dir/aarch64-linux-musl-strip" ]; then printf '%s' "$$cc_dir/aarch64-linux-musl-strip"; \
	elif command -v aarch64-linux-musl-strip >/dev/null 2>&1; then command -v aarch64-linux-musl-strip; \
	elif command -v aarch64-unknown-linux-musl-strip >/dev/null 2>&1; then command -v aarch64-unknown-linux-musl-strip; \
	elif command -v llvm-strip >/dev/null 2>&1; then command -v llvm-strip; \
	elif [ "$$(uname -m)" = "aarch64" ] && command -v strip >/dev/null 2>&1; then command -v strip; \
	fi)
PREBUILT_USB_TOOLS_ASSET ?=
USB_TOOLS_ASSET := build/assets/bin/arm64-v8a/oronix-usb-tools
USB_TOOLS_COMMON_CFLAGS := -std=c11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror

KEYSTORE_PROPERTIES ?=
KEYSTORE ?=
KEY_ALIAS ?=
KEYSTORE_PASS ?=
KEY_PASS ?=
export KEYSTORE_PASS KEY_PASS

ifeq ($(filter $(BUILD_TYPE),release debug),)
$(error BUILD_TYPE must be 'release' or 'debug' (got '$(BUILD_TYPE)'))
endif
ifeq ($(filter $(USE_R8),0 1),)
$(error USE_R8 must be '0' or '1' (got '$(USE_R8)'))
endif

ifeq ($(BUILD_TYPE),release)
D8_MODE_FLAGS := --release
ZIPALIGN_FLAGS := -f -p -z 4
else
D8_MODE_FLAGS := --debug
ZIPALIGN_FLAGS := -f -p 4
endif

JAVA_PATH_PREFIX := $(if $(JAVA_HOME),$(JAVA_HOME)/bin:,)

.PHONY: all check-arch check-sync test cli test-cli usb-tools-asset apk verify-apk clean

all: test test-cli

check-arch:
	./tools/check-arch.sh

check-sync:
	./tools/check-contract-sync.sh "$(WMDROID_DIR)"

# Pure-JVM unit tests: zero android.jar required.
test: check-arch
	@set -eu; \
	JAVAC_BIN=""; JAVA_BIN=""; \
	if [ -n "$(JAVA_HOME)" ] && [ -x "$(JAVA_HOME)/bin/javac" ] && [ -x "$(JAVA_HOME)/bin/java" ]; then \
		JAVAC_BIN="$(JAVA_HOME)/bin/javac"; \
		JAVA_BIN="$(JAVA_HOME)/bin/java"; \
	elif command -v javac >/dev/null 2>&1 && command -v java >/dev/null 2>&1; then \
		JAVAC_BIN="$$(command -v javac)"; \
		JAVA_BIN="$$(command -v java)"; \
	else \
		echo "ERROR: javac/java not found (set JAVA_HOME or install JDK 11+)" >&2; \
		exit 1; \
	fi; \
	TEST_SRCS="$$(find test -name '*.java' | sort)"; \
	if [ -z "$$TEST_SRCS" ]; then echo "ERROR: no test sources found" >&2; exit 1; fi; \
	rm -rf build/test-classes && mkdir -p build/test-classes; \
	"$$JAVAC_BIN" --release 11 -Xlint:deprecation -d build/test-classes \
		java/today/honkai/oronix/usb/UsbBridgeLogic.java \
		$$TEST_SRCS; \
	for f in $$(find test -name '*Test.java' | sort); do \
		cls="$$(printf '%s' "$$f" | sed -e 's|^test/||' -e 's|\.java$$||' -e 's|/|.|g')"; \
		echo "=== $$cls ==="; \
		"$$JAVA_BIN" -cp build/test-classes "$$cls"; \
	done

cli:
	$(MAKE) -C cli all

test-cli:
	$(MAKE) -C cli test

usb-tools-asset:
	@set -eu; \
	if [ -n "$(strip $(PREBUILT_USB_TOOLS_ASSET))" ]; then \
		if [ ! -r "$(PREBUILT_USB_TOOLS_ASSET)" ]; then \
			echo "ERROR: PREBUILT_USB_TOOLS_ASSET not readable: $(PREBUILT_USB_TOOLS_ASSET)" >&2; \
			exit 1; \
		fi; \
		mkdir -p "$$(dirname "$(USB_TOOLS_ASSET)")"; \
		src_real="$$(realpath "$(PREBUILT_USB_TOOLS_ASSET)")"; \
		dst_real="$$(realpath -m "$(USB_TOOLS_ASSET)")"; \
		if [ "$$src_real" != "$$dst_real" ]; then \
			cp -f "$(PREBUILT_USB_TOOLS_ASSET)" "$(USB_TOOLS_ASSET)"; \
		fi; \
		chmod 0755 "$(USB_TOOLS_ASSET)"; \
	else \
		if [ -z "$(strip $(MUSL_CC))" ]; then \
			echo "ERROR: no aarch64-linux-musl compiler found (set MUSL_CC=... or PREBUILT_USB_TOOLS_ASSET=... or install aarch64-linux-musl-gcc / musl-gcc / zig)" >&2; \
			exit 1; \
		fi; \
		rm -rf build/usb-tools-obj build/usb-tools-inc "$(USB_TOOLS_ASSET)"; \
		mkdir -p build/usb-tools-obj "$$(dirname "$(USB_TOOLS_ASSET)")"; \
		CC_BIN="$$(command -v $(firstword $(MUSL_CC)) 2>/dev/null || true)"; \
		if [ -n "$$CC_BIN" ] && grep -qs 'musl-gcc\.specs' "$$CC_BIN" 2>/dev/null; then \
			PIE_CFLAGS="-fno-pie"; \
			PIE_LDFLAGS="-static -no-pie -Wl,--gc-sections"; \
		else \
			PIE_CFLAGS="-fPIE"; \
			PIE_LDFLAGS="-static-pie -Wl,--gc-sections"; \
		fi; \
		EXTRA_INC=""; \
		if ! printf '#include <linux/usbdevice_fs.h>\n' | $(MUSL_CC) -E - >/dev/null 2>&1; then \
			mkdir -p build/usb-tools-inc; \
			if [ -d /usr/include/linux ]; then ln -s /usr/include/linux build/usb-tools-inc/linux; fi; \
			if [ -d /usr/include/asm-generic ]; then ln -s /usr/include/asm-generic build/usb-tools-inc/asm-generic; fi; \
			if [ -d /usr/include/aarch64-linux-gnu/asm ]; then \
				ln -s /usr/include/aarch64-linux-gnu/asm build/usb-tools-inc/asm; \
			elif [ -d /usr/include/asm ]; then \
				ln -s /usr/include/asm build/usb-tools-inc/asm; \
			fi; \
			EXTRA_INC="-idirafter build/usb-tools-inc"; \
		fi; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$EXTRA_INC -DORONIX_USB_MULTICALL -c -o build/usb-tools-obj/oronix_usb.o cli/oronix-usb.c; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$EXTRA_INC -pthread -DORONIX_USB_MULTICALL -c -o build/usb-tools-obj/oronix_usb_serial.o cli/oronix-usb-serial.c; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$EXTRA_INC -pthread -c -o build/usb-tools-obj/vtty_daemon.o cli/vtty_daemon.c; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$EXTRA_INC -DORONIX_USB_MULTICALL -c -o build/usb-tools-obj/oronix_usb_flash.o cli/oronix-usb-flash.c; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$EXTRA_INC -c -o build/usb-tools-obj/main.o cli/oronix_usb_tools_main.c; \
		$(MUSL_CC) $(USB_TOOLS_COMMON_CFLAGS) $$PIE_CFLAGS $$PIE_LDFLAGS -pthread -o "$(USB_TOOLS_ASSET)" \
			build/usb-tools-obj/oronix_usb.o \
			build/usb-tools-obj/oronix_usb_serial.o \
			build/usb-tools-obj/vtty_daemon.o \
			build/usb-tools-obj/oronix_usb_flash.o \
			build/usb-tools-obj/main.o; \
		if [ -n "$(strip $(MUSL_STRIP))" ]; then \
			"$(MUSL_STRIP)" --strip-all "$(USB_TOOLS_ASSET)"; \
		fi; \
	fi
	@ls -lh "$(USB_TOOLS_ASSET)"

apk: check-arch usb-tools-asset
	@test -x "$(BUILD_TOOLS)/aapt2" || { echo "ERROR: aapt2 not found under BUILD_TOOLS=$(BUILD_TOOLS)" >&2; exit 1; }
	@test -x "$(BUILD_TOOLS)/zipalign" || { echo "ERROR: zipalign not found under BUILD_TOOLS=$(BUILD_TOOLS)" >&2; exit 1; }
	@test -x "$(BUILD_TOOLS)/apksigner" || { echo "ERROR: apksigner not found under BUILD_TOOLS=$(BUILD_TOOLS)" >&2; exit 1; }
	@test -x "$(BUILD_TOOLS)/dexdump" || { echo "ERROR: dexdump not found under BUILD_TOOLS=$(BUILD_TOOLS)" >&2; exit 1; }
	@test -f "$(ANDROID_JAR)" || { echo "ERROR: ANDROID_JAR not found: $(ANDROID_JAR)" >&2; exit 1; }
ifeq ($(USE_R8),1)
	@test -f "$(D8_JAR)" || { echo "ERROR: D8_JAR not found: $(D8_JAR)" >&2; exit 1; }
else
	@test -x "$(BUILD_TOOLS)/d8" || { echo "ERROR: d8 not found under BUILD_TOOLS=$(BUILD_TOOLS)" >&2; exit 1; }
endif
	@rm -rf build/classes build/dex build/gen build/res.zip build/base.apk build/aligned.apk build/aapt-rules.pro build/mapping.txt build/oronix-usbbridge.apk build/oronix-usbbridge.apk.idsig
	@mkdir -p build/classes build/dex build/gen
	"$(BUILD_TOOLS)/aapt2" compile --dir res -o build/res.zip
	"$(BUILD_TOOLS)/aapt2" link -o build/base.apk -I "$(ANDROID_JAR)" \
		--manifest AndroidManifest.xml --java build/gen --proguard build/aapt-rules.pro build/res.zip
	PATH="$(JAVA_PATH_PREFIX)$$PATH" javac --release 11 -Xlint:deprecation \
		-classpath "$(ANDROID_JAR)" -d build/classes \
		$$(find java -name '*.java' | sort) build/gen/today/honkai/oronix/usbbridge/R.java
	@rm -f build/classes/today/honkai/oronix/usbbridge/R.class build/classes/today/honkai/oronix/usbbridge/R\$$*.class
ifeq ($(USE_R8),1)
	"$(if $(JAVA_HOME),$(JAVA_HOME)/bin/java,java)" -Xmx1G -cp "$(D8_JAR)" com.android.tools.r8.R8 \
		$(D8_MODE_FLAGS) --min-api 29 --lib "$(ANDROID_JAR)" \
		--pg-conf build/aapt-rules.pro --pg-conf proguard-rules.pro \
		--pg-map-output build/mapping.txt \
		--output build/dex $$(find build/classes -name '*.class' | sort)
else
	PATH="$(JAVA_PATH_PREFIX)$$PATH" "$(BUILD_TOOLS)/d8" $(D8_MODE_FLAGS) --min-api 29 \
		--lib "$(ANDROID_JAR)" --output build/dex $$(find build/classes -name '*.class' | sort)
endif
	python3 -c 'import os, re, sys, zipfile; \
		base, dex_dir, tools_bin = sys.argv[1:4]; \
		dex_files = sorted(f for f in os.listdir(dex_dir) if re.fullmatch(r"classes[0-9]*\.dex", f)); \
		assert dex_files, f"ERROR: no classes*.dex produced in {dex_dir}"; \
		assert os.path.isfile(tools_bin), f"ERROR: missing usb-tools asset: {tools_bin}"; \
		asset_entry = "assets/bin/arm64-v8a/oronix-usb-tools"; \
		tmp = base + ".tmp"; \
		zin = zipfile.ZipFile(base, "r"); \
		zout = zipfile.ZipFile(tmp, "w"); \
		[zout.writestr(zipfile.ZipInfo(i.filename, (1980,1,1,0,0,0)), zin.read(i.filename), compress_type=i.compress_type, compresslevel=(9 if i.compress_type == zipfile.ZIP_DEFLATED else None)) for i in zin.infolist() if not re.fullmatch(r"classes[0-9]*\.dex", i.filename) and not i.filename.startswith("lib/") and i.filename != asset_entry]; \
		[zout.writestr(zipfile.ZipInfo(f, (1980,1,1,0,0,0)), open(os.path.join(dex_dir, f), "rb").read(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9) for f in dex_files]; \
		zout.writestr(zipfile.ZipInfo(asset_entry, (1980,1,1,0,0,0)), open(tools_bin, "rb").read(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9); \
		zin.close(); zout.close(); os.replace(tmp, base)' \
		build/base.apk build/dex "$(USB_TOOLS_ASSET)"
	"$(BUILD_TOOLS)/zipalign" $(ZIPALIGN_FLAGS) build/base.apk build/aligned.apk
	@KEYSTORE_PROPERTIES="$(KEYSTORE_PROPERTIES)" \
	KEYSTORE="$(KEYSTORE)" \
	KEY_ALIAS="$(KEY_ALIAS)" \
	JAVA_HOME="$(JAVA_HOME)" \
	BUILD_TOOLS="$(BUILD_TOOLS)" \
		./tools/sign-apk.sh build/aligned.apk build/oronix-usbbridge.apk
	$(MAKE) verify-apk
	@ls -lh build/oronix-usbbridge.apk

verify-apk:
	PATH="$(JAVA_PATH_PREFIX)$$PATH" python3 tools/verify-apk.py \
		--apk build/oronix-usbbridge.apk \
		--aapt2 "$(BUILD_TOOLS)/aapt2" \
		--apksigner "$(BUILD_TOOLS)/apksigner" \
		--dexdump "$(BUILD_TOOLS)/dexdump" \
		$(if $(strip $(ORONIX_MAIN_APK)),$(if $(wildcard $(ORONIX_MAIN_APK)),--match-signer-apk "$(ORONIX_MAIN_APK)",),) \
		$(if $(EXPECTED_SIGNER_SHA256),--expected-signer-sha256 "$(EXPECTED_SIGNER_SHA256)",)

clean:
	rm -rf build
	$(MAKE) -C cli clean
