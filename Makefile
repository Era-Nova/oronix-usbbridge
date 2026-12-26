ANDROID_SDK_ROOT ?= $(if $(ANDROID_HOME),$(ANDROID_HOME),$(shell ls -d /nix/store/*-androidsdk/libexec/android-sdk 2>/dev/null | head -n 1))
JAVA_HOME ?= $(shell ls -d /nix/store/*-openjdk-21*/bin/javac 2>/dev/null | grep -v 'minimal\|headless' | head -n 1 | sed 's|/bin/javac$$||')
BUILD_TOOLS ?= $(shell ls -d $(ANDROID_SDK_ROOT)/build-tools/* 2>/dev/null | sort -V | tail -n 1)
D8_JAR ?= $(if $(wildcard $(BUILD_TOOLS)/lib/d8.jar),$(BUILD_TOOLS)/lib/d8.jar,$(BUILD_TOOLS)/d8.jar)
ANDROID_JAR ?= $(shell j="$$(ls -d $(ANDROID_SDK_ROOT)/platforms/android-*/android.jar 2>/dev/null | grep -vE 'beta|rc|preview' | sort -V | tail -n 1)"; [ -n "$$j" ] && printf '%s' "$$j" || ls -d $(ANDROID_SDK_ROOT)/platforms/android-*/android.jar 2>/dev/null | sort -V | tail -n 1)

BUILD_TYPE ?= release
USE_R8 ?= $(if $(filter release,$(BUILD_TYPE)),1,0)
ORONIX_MAIN_APK ?= ../../wmdroid/build/oronix.apk
EXPECTED_SIGNER_SHA256 ?=
MAX_APK_BYTES ?= $(if $(filter release,$(BUILD_TYPE)),102400,0)
WMDROID_DIR ?= ../../wmdroid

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

.PHONY: all check-arch check-sync test cli test-cli apk verify-apk clean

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

apk: check-arch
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
		base, dex_dir = sys.argv[1:3]; \
		dex_files = sorted(f for f in os.listdir(dex_dir) if re.fullmatch(r"classes[0-9]*\.dex", f)); \
		assert dex_files, f"ERROR: no classes*.dex produced in {dex_dir}"; \
		tmp = base + ".tmp"; \
		zin = zipfile.ZipFile(base, "r"); \
		zout = zipfile.ZipFile(tmp, "w"); \
		[zout.writestr(zipfile.ZipInfo(i.filename, (1980,1,1,0,0,0)), zin.read(i.filename), compress_type=i.compress_type, compresslevel=(9 if i.compress_type == zipfile.ZIP_DEFLATED else None)) for i in zin.infolist() if not re.fullmatch(r"classes[0-9]*\.dex", i.filename) and not i.filename.startswith("lib/")]; \
		[zout.writestr(zipfile.ZipInfo(f, (1980,1,1,0,0,0)), open(os.path.join(dex_dir, f), "rb").read(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9) for f in dex_files]; \
		zin.close(); zout.close(); os.replace(tmp, base)' \
		build/base.apk build/dex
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
		$(if $(EXPECTED_SIGNER_SHA256),--expected-signer-sha256 "$(EXPECTED_SIGNER_SHA256)",) \
		--max-bytes "$(MAX_APK_BYTES)"

clean:
	rm -rf build
	$(MAKE) -C cli clean
