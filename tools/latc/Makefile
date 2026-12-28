CC ?= cc
X86_CC ?= $(CC)
AR ?= ar
HOST_ARCH := $(shell uname -m)
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11
FUZZ_CC ?= clang
CPPFLAGS += -Icompiler -I../../include
CPPFLAGS += -I../../build64
CPPFLAGS += -Inative/include -Inative/format \
	-Inative/runtime -Iaot-v2/include -Iaot-v2/runtime \
	-Iaot-v2/compiler -Iaot-v2/common \
	$(shell pkg-config --cflags glib-2.0)
LDLIBS += $(shell pkg-config --libs glib-2.0)

BUILD := build
export LATC_TEST_FILE_DIGEST ?= $(abspath $(if $(INSTALL_PREFIX),$(INSTALL_PREFIX)/bin,$(BUILD))/latc)
export LATC_FAKE_REAL ?= $(abspath $(BUILD)/latc)

BUILD_ID_HEADER := $(BUILD)/latc-build-id-generated.h
FILE_DIGEST_OBJ := $(BUILD)/aot-v2/common/file-digest.o \
	$(addprefix $(BUILD)/aot-v2/common/blake3/,blake3.o blake3_dispatch.o blake3_portable.o)
ifneq ($(filter loongarch64-%,$(shell $(CC) -dumpmachine)),)
FILE_DIGEST_OBJ += $(BUILD)/aot-v2/common/blake3/blake3_lsx.o
$(FILE_DIGEST_OBJ): CPPFLAGS += -DLAT_BLAKE3_HAS_LSX=1
$(BUILD)/aot-v2/common/blake3/blake3_lsx.o: CFLAGS += -mlsx -fno-lto
ifeq ($(shell $(CC) -mlasx -x c -fsyntax-only /dev/null >/dev/null 2>&1 && printf yes),yes)
FILE_DIGEST_OBJ += $(BUILD)/aot-v2/common/blake3/blake3_lasx.o
$(FILE_DIGEST_OBJ): CPPFLAGS += -DLAT_BLAKE3_HAS_LASX=1
$(BUILD)/aot-v2/common/blake3/blake3_lasx.o: CPPFLAGS += -DLAT_BLAKE3_HAS_LSX=1
$(BUILD)/aot-v2/common/blake3/blake3_lasx.o: CFLAGS += -mlasx -fno-lto
endif
endif

.PHONY: all clean test test-native test-native-shell test-native-long-tb \
	 test-native-config-replay test-native-tu-config test-native-config-plan test-native-constants \
	 test-native-tu-extract \
		test-aot-v2 \
		test-aot-v2-translated test-aot-v2-pie test-aot-v2-runner \
		test-aot-v2-glibc-runner test-aot-v2-signal-runner \
		test-aot-v2-invalidation \
test-aot-v2-fork test-aot-v2-session-lifecycle \
test-aot-v2-deferred-compile test-latcd-once \
		test-latcd-service test-latcd-scheduler test-latcd-pipeline \
		test-latcd-runner \
		test-aot-v2-real-app \
		test-aot-v2-complex-apps \
		test-aot-v2-sanitize test-aot-v2-tsan test-aot-v2-libfuzzer \
		test-aot-v2-build-id \
		test-aot-v2-install


all: $(BUILD)/latc $(BUILD)/latcd/latcd

# Directly linked tests also embed the ID, including tests that include main.c.
BUILD_ID_USERS := $(BUILD)/compiler/latc.o $(BUILD)/latcd/main.o \
	$(BUILD)/aot-v2/liblat-aot-runtime.so.2 \
	$(addprefix $(BUILD)/tests/,test-latcd-channel test-latcd-coverage \
	  test-latcd-session test-journal-store test-module-coverage \
	  test-native-format test-native-tu-extract test-auto-config)
$(BUILD_ID_USERS): private CPPFLAGS += -include $(BUILD_ID_HEADER)
$(BUILD_ID_USERS): $(BUILD_ID_HEADER)

.PHONY: check-build-id
$(BUILD_ID_HEADER): check-build-id
	@mkdir -p $(dir $@)
	@python3 scripts/compute-aot-v2-build-id.py ../.. --header "$@" \
	  $(if $(AOT_V2_BUILD_ID),--build-id "$(AOT_V2_BUILD_ID)")

test-native-config-replay:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(TBSET)" -a -n "$(WORK)" || \
	  { echo "usage: make test-native-config-replay INSTALL_PREFIX=... X86_GUEST=... TBSET=... WORK=..."; exit 2; }
	python3 tests/test-native-config-replay.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(TBSET)" "$(WORK)"

test-native-tu-config:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(TBSET)" -a -n "$(WORK)" || \
	  { echo "usage: make test-native-tu-config INSTALL_PREFIX=... X86_GUEST=... TBSET=... WORK=..."; exit 2; }
	python3 tests/test-native-tu-config.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(TBSET)" "$(WORK)"

test-native-config-plan:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(EXPORTS)" -a -n "$(EXPECTED)" -a -n "$(WORK)" || \
	  { echo "usage: make test-native-config-plan INSTALL_PREFIX=... EXPORTS=... EXPECTED=... WORK=..."; exit 2; }
	python3 tests/test-native-config-plan.py "$(INSTALL_PREFIX)/bin/latc" "$(EXPORTS)" "$(EXPECTED)" "$(WORK)"

test-native-tu-extract:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(EXPORTS)" -a -n "$(PLANS)" -a -n "$(WORK)"
	python3 tests/test-native-tu-extract.py "$(INSTALL_PREFIX)/bin/latc" "$(EXPORTS)" "$(PLANS)" "$(WORK)"

$(BUILD)/latc: $(BUILD)/compiler/latc.o $(BUILD)/compiler/tbset.o \
		$(BUILD)/aot-v2/common/latc-elf-source.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/aot-v2/compiler/module-pack.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/native/format/native-image.o \
		$(BUILD)/native/format/native-tu-plan.o \
		$(BUILD)/native/format/native-tu-audit.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/latcd/latcd: $(BUILD)/latcd/main.o $(BUILD)/latcd/protocol.o \
		$(BUILD)/latcd/journal-store.o $(BUILD)/aot-v2/common/key-journal.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/native/format/native-image.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS) -pthread -ldl

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/tests/x86-exit42: tests/x86-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-pie-exit42: tests/x86-pie-exit42.S
	@mkdir -p $(dir $@)
	$(X86_CC) -nostdlib -pie -Wl,--no-dynamic-linker -Wl,--build-id=none \
	  -o $@ $<

$(BUILD)/tests/x86-exit-add42: tests/x86-exit-add42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-exit-loop42: tests/x86-exit-loop42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-exit-memory42: tests/x86-exit-memory42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-exit-call42: tests/x86-exit-call42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-write-exit42: tests/x86-write-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-stack-exit42: tests/x86-stack-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-brk-exit42: tests/x86-brk-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-mmap-exit42: tests/x86-mmap-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-file-exit42: tests/x86-file-exit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-open-error42: tests/x86-open-error42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-c-exit42: tests/x86-c-start.S tests/x86-c-exit42.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -fno-stack-protector -nostdlib -static -no-pie \
	  -Wl,--build-id=none -o $@ $^

$(BUILD)/tests/x86-aot-v2-invalidation: tests/x86-aot-v2-invalidation.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -g -Wall -Wextra -Werror -o $@ $< -ldl -pthread

$(BUILD)/tests/x86-aot-v2-fork: tests/x86-aot-v2-fork.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -g -Wall -Wextra -Werror -fPIE -pie \
	  -Wl,--build-id=none -o $@ $< -pthread

$(BUILD)/tests/x86-aot-v2-session: tests/x86-aot-v2-session.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -g -Wall -Wextra -Werror -fPIE -pie \
	  -Wl,--build-id=none -o $@ $< -pthread

$(BUILD)/tests/x86-aot-v2-invalidation-plugin.so: \
		tests/x86-aot-v2-invalidation-plugin.S
	@mkdir -p $(dir $@)
	$(X86_CC) -nostdlib -shared -fPIC -Wl,-z,now -Wl,-z,relro \
	  -Wl,-e,latc_invalidation_entry \
	  -Wl,--build-id=sha1 -o $@ $<

$(BUILD)/tests/x86-indirect-call42: tests/x86-indirect-call42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-runtime-indirect-call42: tests/x86-runtime-indirect-call42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-helper-state42: tests/x86-helper-state42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-ifunc-like42: tests/x86-ifunc-like42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-auxv42: tests/x86-auxv42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-addr32-call42: tests/x86-addr32-call42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-tls42: tests/x86-tls-start.S tests/x86-tls42.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -fno-stack-protector -fno-tree-vectorize \
	  -fno-tree-loop-distribute-patterns -nostdlib -static -no-pie \
	  -Wl,--build-id=none -o $@ $^

$(BUILD)/tests/x86-prlimit42: tests/x86-prlimit42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-getrandom42: tests/x86-getrandom42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-readlinkat42: tests/x86-readlinkat42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-readlink42: tests/x86-readlink42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-newfstatat42: tests/x86-newfstatat42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-mprotect42: tests/x86-mprotect42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-fstat42: tests/x86-fstat42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-entry-regs42: tests/x86-entry-regs42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-long-tb-exit42: tests/x86-long-tb-exit42.S
	@mkdir -p $(dir $@)
	$(X86_CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-exit-group42: tests/x86-exit-group42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-argv-env42: tests/x86-argv-env42.S
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-static-hello: tests/x86-static-hello.S
	@mkdir -p $(dir $@)
	$(X86_CC) -nostdlib -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-config-cvt: tests/x86-config-cvt.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fno-inline -nostdlib -static -no-pie \
	  -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-glibc-hello: tests/x86-glibc-hello.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -static -no-pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-signal-recover: tests/x86-signal-recover.c \
		tests/x86-signal-sites.S
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -static -no-pie -Wl,--build-id=none -o $@ $^

$(BUILD)/tests/x86-signal-recover.tbset: \
		$(BUILD)/tests/x86-signal-recover
	python3 tests/make-symbol-tbset.py $< \
	  'signal_.*_(site|fault|resume)' $@

$(BUILD)/tests/x86-dynamic-hello: tests/x86-glibc-hello.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIE -pie -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-dlopen-plugin.so: tests/x86-dlopen-plugin.c \
		tests/x86-dlopen-signal.S
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIC -shared -Wl,-e,latc_plugin_entry \
	  -Wl,--build-id=none -o $@ $^

$(BUILD)/tests/x86-dlopen-main: tests/x86-dlopen-main.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIE -pie -Wl,--build-id=none -o $@ $< -ldl -pthread

$(BUILD)/tests/x86-semantics-startup.so: tests/x86-semantics-startup.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIC -shared -Wl,-e,semantic_startup_entry \
	  -Wl,-soname,liblatc-semantics-startup.so -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-semantics-plugin.so: tests/x86-semantics-plugin.c \
		tests/x86-semantics-plugin.map
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIC -shared -Wl,-e,semantic_plugin_entry \
	  -Wl,--version-script=tests/x86-semantics-plugin.map \
	  -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-semantics-preload.so: tests/x86-semantics-preload.c
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIC -shared -Wl,-e,semantic_preload_entry \
	  -Wl,--build-id=none -o $@ $<

$(BUILD)/tests/x86-semantics-main: tests/x86-semantics-main.c \
		$(BUILD)/tests/x86-semantics-startup.so
	@mkdir -p $(dir $@)
	$(X86_CC) -O2 -fPIE -pie -rdynamic -Wl,--build-id=none \
	  -L$(BUILD)/tests -Wl,-rpath,/tmp \
	  -o $@ $< $(BUILD)/tests/x86-semantics-startup.so -ldl

test: all \
	$(BUILD)/tests/test-file-digest \
	$(BUILD)/tests/test-native-constants \
	$(BUILD)/tests/test-native-tu-plan \
	$(BUILD)/tests/test-native-tu-extract \
	$(BUILD)/tests/test-native-tu-audit \
	$(BUILD)/tests/test-translation-config \
	$(BUILD)/tests/test-native-format \
	$(BUILD)/tests/test-native-relocate $(BUILD)/tests/test-native-dispatch \
	$(BUILD)/tests/test-aot-recover-tu \
	$(BUILD)/tests/test-auto-config \
	$(BUILD)/tests/test-aot-v2-module-pack \
	$(BUILD)/tests/test-latcd-protocol \
	$(BUILD)/tests/test-latcd-client \
	$(BUILD)/tests/test-latcd-session \
	$(BUILD)/tests/test-aot-v2-guest-elf-map \
	$(BUILD)/tests/test-x86-linux-user \
	$(BUILD)/tests/x86-exit42 $(BUILD)/tests/x86-pie-exit42 \
	$(BUILD)/tests/x86-exit-add42 \
	$(BUILD)/tests/x86-exit-loop42 $(BUILD)/tests/x86-exit-memory42 \
	$(BUILD)/tests/x86-exit-call42 $(BUILD)/tests/x86-write-exit42 \
	$(BUILD)/tests/x86-stack-exit42 $(BUILD)/tests/x86-brk-exit42 \
	$(BUILD)/tests/x86-mmap-exit42 $(BUILD)/tests/x86-file-exit42 \
	$(BUILD)/tests/x86-open-error42 $(BUILD)/tests/x86-c-exit42 \
	$(BUILD)/tests/x86-indirect-call42 \
	$(BUILD)/tests/x86-runtime-indirect-call42 \
	$(BUILD)/tests/x86-helper-state42 \
	$(BUILD)/tests/x86-ifunc-like42 \
	$(BUILD)/tests/x86-auxv42 \
	$(BUILD)/tests/x86-addr32-call42 \
	$(BUILD)/tests/x86-tls42 \
	$(BUILD)/tests/x86-prlimit42 \
	$(BUILD)/tests/x86-getrandom42 \
	$(BUILD)/tests/x86-readlink42 \
	$(BUILD)/tests/x86-newfstatat42 \
	$(BUILD)/tests/x86-readlinkat42 \
	$(BUILD)/tests/x86-mprotect42 \
	$(BUILD)/tests/x86-fstat42 \
	$(BUILD)/tests/x86-entry-regs42 \
	$(BUILD)/tests/x86-long-tb-exit42 \
	$(BUILD)/tests/x86-exit-group42 \
	$(BUILD)/tests/x86-argv-env42 \
	$(BUILD)/tests/x86-static-hello $(BUILD)/tests/x86-glibc-hello
	sh -n scripts/compile-native-elf.sh scripts/compile-native-image.sh \
	  scripts/link-native-shell.sh scripts/link-aot-v2-module.sh \
	  scripts/compile-aot-v2-module.sh \
	  tests/test-aot-v2-runner.sh tests/test-aot-v2-glibc-runner.sh \
	  tests/test-aot-v2-signal-runner.sh tests/test-aot-v2-pie.sh \
	  tests/test-aot-v2-invalidation.sh tests/test-latcd-once.sh \
  tests/test-aot-v2-fork.sh tests/test-aot-v2-session-lifecycle.sh \
  tests/test-aot-v2-deferred-compile.sh \
	  tests/fake-latc-invalid-module.sh tests/fake-latc-fail.sh \
	  tests/test-latcd-service.sh \
	  tests/fake-latc-slow.sh tests/fake-latc-cpu.sh \
	  tests/test-latcd-runner.sh tests/test-aot-v2-real-app.sh \
	  tests/test-aot-v2-complex-apps.sh tests/test-compile-native-one-pass.sh \
	  tests/test-compile-aot-native-direct.sh \
	  scripts/prepare-complex-rootfs.sh
	sh tests/test-compile-aot-native-direct.sh scripts/compile-aot.sh
	sh tests/test-compile-native-one-pass.sh scripts/compile-native-image.sh
	python3 tests/test-check-aot-v2-coverage.py \
	  tests/check-aot-v2-coverage.py
	$(BUILD)/tests/test-native-format $(BUILD)/tests/native-image
	$(BUILD)/tests/test-native-format $(BUILD)/tests/base.native \
	  $(BUILD)/tests/delta.native $(BUILD)/tests/merged.native
	$(BUILD)/tests/test-native-relocate
	$(BUILD)/tests/test-native-tu-plan
	$(BUILD)/tests/test-native-tu-extract
	$(BUILD)/tests/test-native-tu-audit
	$(BUILD)/tests/test-native-constants $(BUILD)/tests/constant-base.native \
	  $(BUILD)/tests/constant-delta.native $(BUILD)/tests/constant-merged.native
	$(BUILD)/tests/test-native-dispatch
	$(BUILD)/tests/test-aot-recover-tu
	$(BUILD)/tests/test-aot-v2-module-pack
	$(BUILD)/tests/test-module-coverage $(abspath $(BUILD)/latc)
	$(BUILD)/tests/test-tb-key-set
	timeout 20 $(BUILD)/tests/test-aot-v2-coverage-window
	python3 tests/test-aot-v2-coverage-ledger.py scripts/audit-aot-v2-coverage.py
	$(BUILD)/tests/test-key-journal
	$(BUILD)/tests/test-journal-store
	$(BUILD)/tests/test-latcd-coverage
	$(BUILD)/tests/test-latcd-channel
	$(BUILD)/tests/test-latcd-protocol
	$(BUILD)/tests/test-latcd-client
	mkdir -p "$${TMPDIR:-$$HOME/tmp}"
	TMPDIR="$${TMPDIR:-$$HOME/tmp}" $(BUILD)/tests/test-latcd-session
	mkdir -p "$${TMPDIR:-$$HOME/tmp}"
	TMPDIR="$${TMPDIR:-$$HOME/tmp}" $(BUILD)/tests/test-auto-config
	$(BUILD)/tests/test-file-digest
	$(BUILD)/tests/test-translation-config
	$(BUILD)/tests/test-aot-v2-guest-elf-map \
	  $(BUILD)/tests/x86-pie-exit42 $(BUILD)/tests/x86-pie-exit42 \
	  $(BUILD)/tests/x86-exit42
	$(BUILD)/tests/test-x86-linux-user
	LC_ALL=C readelf -h $(BUILD)/tests/x86-pie-exit42 | \
	  grep -Eq 'Type:.*DYN'
	! LC_ALL=C readelf -lW $(BUILD)/tests/x86-pie-exit42 | grep -q INTERP
	$(BUILD)/latc inspect-native --json $(BUILD)/tests/native-image | \
	  python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["execution_model"] == "lat-native-image"; assert d["tbs"] == 1; assert d["relocations"] == 1'
	python3 tests/analyze-native-relocations.py \
	  $(BUILD)/tests/native-image | \
	  python3 -c 'import json,sys; d=json.load(sys.stdin)[0]; assert d["tb_count"] == 1; assert d["relocation_count"] == 1; assert d["pc_map_count"] == 0'
	$(MAKE) test-aot-v2
	python3 tests/test-tcg-jit-regions.py
	python3 tests/test-aot-v2-submission-signals.py
	python3 tests/test-native-search-data.py
	python3 tests/test-native-tu-relocations.py
	python3 tests/test-native-constant-export.py
	python3 tests/test-fwait-constant-emitter.py
	python3 tests/test-ir2-provenance.py
	python3 tests/test-final-provenance.py
	python3 tests/test-aot-metadata-buffer.py
	python3 tests/test-terminal-trap.py
	python3 tests/test-module-selection-environment.py scripts/compile-aot-v2-module.sh
	python3 tests/test-module-runtime-prefix.py
	python3 tests/test-cache-generation-timing.py

$(BUILD)/tests/test-latcd-protocol: \
		aot-v2/tests/test-latcd-protocol.c $(BUILD)/latcd/protocol.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

test: $(BUILD)/tests/test-module-coverage

test: $(BUILD)/tests/test-tb-key-set

test: $(BUILD)/tests/test-key-journal
test: $(BUILD)/tests/test-journal-store
test: $(BUILD)/tests/test-aot-v2-coverage-window

$(BUILD)/tests/test-aot-v2-coverage-window: tests/test-aot-v2-coverage-window.c \
		../../include/latc-aot-v2-coverage.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ $<

$(BUILD)/tests/test-journal-store: aot-v2/tests/test-journal-store.c \
		$(BUILD)/aot-v2/runtime/latcd-client.o \
		$(BUILD)/latcd/journal-store.o $(BUILD)/aot-v2/common/key-journal.o \
		$(BUILD)/aot-v2/common/translation-config.o $(BUILD)/latcd/protocol.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o $(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/native/format/native-image.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ aot-v2/tests/test-journal-store.c \
	  $(filter %.o,$^) $(LDLIBS) -pthread -ldl

$(BUILD)/tests/test-key-journal: aot-v2/tests/test-key-journal.c \
		aot-v2/common/key-journal.c aot-v2/include/lat-key-journal.h
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ \
  aot-v2/tests/test-key-journal.c aot-v2/common/key-journal.c -pthread -Wl,--wrap=pread

$(BUILD)/tests/test-tb-key-set: aot-v2/tests/test-tb-key-set.c \
		$(BUILD)/aot-v2/common/tb-key-set.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

test: $(BUILD)/tests/test-latcd-coverage
test: $(BUILD)/tests/test-latcd-channel

$(BUILD)/tests/test-latcd-channel: aot-v2/tests/test-latcd-channel.c \
		aot-v2/runtime/latcd-client.c $(BUILD)/latcd/protocol.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/native/format/native-image.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ \
	  aot-v2/tests/test-latcd-channel.c aot-v2/runtime/latcd-client.c \
	  $(filter %.o,$^) $(LDLIBS) -pthread -ldl

$(BUILD)/tests/test-latcd-channel $(BUILD)/tests/test-latcd-coverage \
$(BUILD)/tests/test-latcd-session $(BUILD)/tests/test-journal-store: \
		latcd/main.c latcd/native-storage.inc.c

$(BUILD)/tests/test-latcd-channel $(BUILD)/tests/test-latcd-coverage: \
		$(BUILD)/latcd/journal-store.o $(BUILD)/aot-v2/common/key-journal.o \
		$(BUILD)/aot-v2/common/translation-config.o

$(BUILD)/tests/test-latcd-session: aot-v2/tests/test-latcd-session.c \
		aot-v2/runtime/latcd-client.c $(BUILD)/latcd/protocol.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/latcd/journal-store.o $(BUILD)/aot-v2/common/key-journal.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/native/format/native-image.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ \
	  aot-v2/tests/test-latcd-session.c aot-v2/runtime/latcd-client.c \
	  $(filter %.o,$^) $(LDLIBS) -pthread -ldl

$(BUILD)/tests/test-latcd-coverage: aot-v2/tests/test-latcd-coverage.c \
		aot-v2/tests/elf-fixture.c $(BUILD)/latcd/protocol.o \
		$(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/native/format/native-image.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Iaot-v2/tests -o $@ \
	  aot-v2/tests/test-latcd-coverage.c aot-v2/tests/elf-fixture.c \
	  $(filter %.o,$^) $(LDLIBS) -pthread -ldl

$(BUILD)/tests/test-latcd-coverage: aot-v2/tests/test-module-coverage.c \
		aot-v2/tests/elf-fixture.h

$(BUILD)/tests/test-module-coverage: aot-v2/tests/test-module-coverage.c \
		aot-v2/tests/elf-fixture.c $(BUILD)/aot-v2/compiler/module-inspect.o \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/aot-v2/common/tb-key-set.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Iaot-v2/tests -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/tests/test-aot-recover-tu: tests/test-aot-recover-tu.c \
		../../target/i386/latx/include/aot_recover_tu.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(abspath ../../target/i386/latx/include) \
	  -o $@ $<

$(BUILD)/tests/test-latcd-client: aot-v2/tests/test-latcd-client.c \
		aot-v2/runtime/latcd-client.c $(BUILD)/latcd/protocol.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/test-aot-v2-format: aot-v2/tests/test-format.c \
		$(BUILD)/aot-v2/runtime/elf-validate.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/test-aot-v2-elf-mutate: \
		aot-v2/tests/test-elf-mutate.c aot-v2/tests/elf-fixture.c \
		$(BUILD)/aot-v2/runtime/elf-validate.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/test-aot-v2-elf-mutate-sanitize: \
		aot-v2/tests/test-elf-mutate.c aot-v2/tests/elf-fixture.c \
		aot-v2/runtime/elf-validate.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(CPPFLAGS) $(CFLAGS) -O1 -fno-omit-frame-pointer \
	  -fsanitize=address,undefined -o $@ $^

$(BUILD)/tests/fuzz-aot-v2-elf: aot-v2/fuzz/fuzz-elf-validate.c \
		aot-v2/runtime/elf-validate.c
	@mkdir -p $(dir $@)
	$(FUZZ_CC) $(CPPFLAGS) $(CFLAGS) -O1 -fno-omit-frame-pointer \
	  -fsanitize=fuzzer,address,undefined -o $@ $^

test-aot-v2-sanitize: $(BUILD)/tests/test-aot-v2-elf-mutate-sanitize
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
	  UBSAN_OPTIONS=halt_on_error=1 $<

test-aot-v2-libfuzzer: $(BUILD)/tests/fuzz-aot-v2-elf \
		$(BUILD)/tests/test-aot-v2-elf-mutate
	rm -rf $(BUILD)/tests/aot-v2-elf-corpus
	mkdir -p $(BUILD)/tests/aot-v2-elf-corpus
	$(BUILD)/tests/test-aot-v2-elf-mutate --write-seed \
	  $(BUILD)/tests/aot-v2-elf-corpus/valid-elf
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
	  UBSAN_OPTIONS=halt_on_error=1 $(BUILD)/tests/fuzz-aot-v2-elf \
	  -runs=100000 -max_len=4096 $(BUILD)/tests/aot-v2-elf-corpus

$(BUILD)/tests/test-aot-v2-registry: aot-v2/tests/test-registry.c \
		$(BUILD)/aot-v2/runtime/registry.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ -pthread

$(BUILD)/tests/test-aot-v2-registry-tsan: aot-v2/tests/test-registry.c \
		aot-v2/runtime/registry.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -O1 -fno-omit-frame-pointer \
	  -fsanitize=thread -o $@ $^ -pthread

test-aot-v2-tsan: $(BUILD)/tests/test-aot-v2-registry-tsan
	TSAN_OPTIONS=halt_on_error=1 $<

ifeq ($(HOST_ARCH),loongarch64)
ifeq ($(shell $(CC) -mlsx -x c -fsyntax-only /dev/null >/dev/null 2>&1 && printf yes),yes)
AOT_V2_PC_MAP_SIMD_OBJ := $(BUILD)/aot-v2/runtime/pc-map-lsx.o
AOT_V2_PC_MAP_SIMD_CPPFLAGS := -DLAT_AOT_PC_MAP_HAS_LSX=1
$(BUILD)/aot-v2/runtime/pc-map-lsx.o: CFLAGS += -mlsx -fno-lto
endif
$(BUILD)/aot-v2/runtime/module-loader.o: CPPFLAGS += $(AOT_V2_PC_MAP_SIMD_CPPFLAGS)
$(BUILD)/aot-v2/liblat-aot-runtime.so.2: aot-v2/runtime/runtime-abi.c \
		aot-v2/runtime/runtime-entry.S \
		aot-v2/runtime/runtime.map
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -Wl,-soname,liblat-aot-runtime.so.2 \
	  -Wl,--version-script=aot-v2/runtime/runtime.map \
	  -Wl,--build-id=sha1 -o $@ aot-v2/runtime/runtime-abi.c \
	  aot-v2/runtime/runtime-entry.S

$(BUILD)/aot-v2/fixture.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
		  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
		  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
		  -Wl,--unique=.rodata.lat.map \
		  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-bad-descriptor.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_DESCRIPTOR_SOURCE_BYTE=0x12 \
		  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
		  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
		  -Wl,--unique=.rodata.lat.map \
		  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-bad-pc-map.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_BAD_PC_MAP=1 \
	  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
	  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
	  -Wl,--unique=.rodata.lat.map \
	  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-stack-delta.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_STACK_DELTA=1 \
		  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
		  -Wl,--unique=.rodata.lat.tb \
		  -Wl,--unique=.rodata.lat.map \
		  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-compact.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_COMPACT_PC_MAP=1 \
	  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
	  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
	  -Wl,--unique=.rodata.lat.map \
	  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-compact-bad-pc-map.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_COMPACT_PC_MAP=1 \
	  -DLAT_AOT_FIXTURE_COMPACT_BAD_PC_MAP=1 \
	  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
	  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
	  -Wl,--unique=.rodata.lat.map \
	  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-compact-tb.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_COMPACT_TB_TABLE=1 \
	  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
	  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
	  -Wl,--unique=.rodata.lat.map \
	  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/aot-v2/fixture-compact-bad-tb.so: aot-v2/tests/fixture.c \
		aot-v2/tests/fixture-entry.S aot-v2/tests/module.map \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -O2 -fPIC -shared -nostdlib \
	  -DLAT_AOT_FIXTURE_COMPACT_TB_TABLE=1 \
	  -DLAT_AOT_FIXTURE_COMPACT_BAD_TB=1 \
	  -Wl,-z,defs -Wl,-z,now -Wl,-z,relro \
	  -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
	  -Wl,--unique=.rodata.lat.map \
	  -Wl,--unique=.data.rel.ro.lat.module \
	  -Wl,--version-script=aot-v2/tests/module.map \
	  -Wl,--build-id=sha1 \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -o $@ \
	  aot-v2/tests/fixture.c aot-v2/tests/fixture-entry.S
	chmod go-w $@

$(BUILD)/tests/test-aot-v2-loader: aot-v2/tests/test-loader.c \
		$(BUILD)/aot-v2/runtime/module-loader.o \
		$(AOT_V2_PC_MAP_SIMD_OBJ) \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/runtime/registry.o \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(AOT_V2_PC_MAP_SIMD_CPPFLAGS) $(CFLAGS) -o $@ \
	  aot-v2/tests/test-loader.c \
	  $(BUILD)/aot-v2/runtime/module-loader.o \
	  $(AOT_V2_PC_MAP_SIMD_OBJ) \
	  $(BUILD)/aot-v2/runtime/elf-validate.o \
	  $(BUILD)/aot-v2/runtime/registry.o \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -ldl -pthread

# The host test reads the CPU state written by the runner's generated code.
# Recheck the selected runner even when its path changes to an older binary.
.PHONY: check-translated-offsets
$(BUILD)/tests/latx-x86-env-offsets.h: check-translated-offsets
	@mkdir -p $(dir $@)
	@set -e; tmp=$$(mktemp "$@.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	  $(if $(AOT_V2_RUNTIME_DIR),LD_LIBRARY_PATH="$(AOT_V2_RUNTIME_DIR)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}") \
	    "$(or $(AOT_V2_RUNNER),$(LATC_AOT_RUNNER),latx-x86_64)" \
	    --latc-print-x86-env-offsets > "$$tmp"; \
	  grep -q '^#define LATC_X86_ENV_BUILD_ID ' "$$tmp"; \
	  cmp -s "$$tmp" "$@" || mv "$$tmp" "$@"

$(BUILD)/tests/test-aot-v2-translated-module: \
		$(BUILD)/tests/latx-x86-env-offsets.h \
		aot-v2/tests/test-translated-module.c \
		$(BUILD)/aot-v2/runtime/module-loader.o \
		$(AOT_V2_PC_MAP_SIMD_OBJ) \
		$(BUILD)/aot-v2/runtime/elf-validate.o \
		$(BUILD)/aot-v2/runtime/registry.o \
		$(BUILD)/aot-v2/compiler/module-pack.o \
		$(BUILD)/native/format/native-image.o \
		$(BUILD)/native/format/native-tu-audit.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/aot-v2/liblat-aot-runtime.so.2 \
		native/runtime/enter-x86.S native/runtime/guest-loader.c
	@mkdir -p $(dir $@)
	$(CC) -I$(BUILD)/tests $(CPPFLAGS) $(CFLAGS) -o $@ \
	  aot-v2/tests/test-translated-module.c \
	  $(BUILD)/aot-v2/runtime/module-loader.o \
	  $(AOT_V2_PC_MAP_SIMD_OBJ) \
	  $(BUILD)/aot-v2/runtime/elf-validate.o \
	  $(BUILD)/aot-v2/runtime/registry.o \
	  $(BUILD)/aot-v2/compiler/module-pack.o \
	  $(BUILD)/native/format/native-image.o native/runtime/enter-x86.S \
	  $(BUILD)/native/format/native-tu-audit.o \
	  $(BUILD)/aot-v2/common/translation-config.o \
	  native/runtime/guest-loader.c \
	  $(FILE_DIGEST_OBJ) \
	  -L$(BUILD)/aot-v2 -Wl,--no-as-needed \
	  -l:liblat-aot-runtime.so.2 -ldl -pthread $(LDLIBS)

AOT_V2_NATIVE_TESTS := $(BUILD)/aot-v2/liblat-aot-runtime.so.2 \
	$(BUILD)/aot-v2/fixture.so \
	$(BUILD)/aot-v2/fixture-bad-descriptor.so \
	$(BUILD)/aot-v2/fixture-bad-pc-map.so \
	$(BUILD)/aot-v2/fixture-stack-delta.so \
		$(BUILD)/aot-v2/fixture-compact.so \
		$(BUILD)/aot-v2/fixture-compact-tb.so \
		$(BUILD)/aot-v2/fixture-compact-bad-tb.so \
		$(BUILD)/aot-v2/fixture-compact-bad-pc-map.so \
	$(BUILD)/tests/test-aot-v2-loader
endif

test-aot-v2: $(BUILD)/tests/test-aot-v2-format \
		$(BUILD)/tests/test-aot-v2-elf-mutate \
		$(BUILD)/tests/test-aot-v2-registry $(AOT_V2_NATIVE_TESTS)
	$(BUILD)/tests/test-aot-v2-format
	$(BUILD)/tests/test-aot-v2-elf-mutate
	$(BUILD)/tests/test-aot-v2-registry
ifeq ($(HOST_ARCH),loongarch64)
	LC_ALL=C readelf -h $(BUILD)/aot-v2/fixture.so | grep -q 'DYN (Shared object file)'
	LC_ALL=C readelf -lW $(BUILD)/aot-v2/fixture.so | \
	  awk '/ LOAD / && $$0 ~ /W/ && $$0 ~ /E/ { bad=1 } END { exit bad }'
	LC_ALL=C readelf -d $(BUILD)/aot-v2/fixture.so | \
	  grep -q 'Shared library: \[liblat-aot-runtime.so.2\]'
	! LC_ALL=C readelf -d $(BUILD)/aot-v2/fixture.so | grep -Eq 'RPATH|RUNPATH'
	LC_ALL=C readelf --dyn-syms -W $(BUILD)/aot-v2/fixture.so | \
	  grep -q 'lat_aot_module_v2'
	LC_ALL=C readelf -SW $(BUILD)/aot-v2/fixture.so | grep -q '.note.lat.aot'
	LC_ALL=C readelf -SW $(BUILD)/aot-v2/fixture.so | grep -q '.rodata.lat.tb'
	LC_ALL=C readelf -SW $(BUILD)/aot-v2/fixture.so | grep -q '.rodata.lat.map'
	LC_ALL=C readelf -SW $(BUILD)/aot-v2/fixture.so | grep -q '.text.lat.tu'
	LC_ALL=C readelf -SW $(BUILD)/aot-v2/fixture.so | grep -q '.data.rel.ro.lat.module'
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader \
	  $(abspath $(BUILD)/aot-v2/fixture.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader \
	  $(abspath $(BUILD)/aot-v2/fixture-stack-delta.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader \
	  $(abspath $(BUILD)/aot-v2/fixture-compact.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader \
	  $(abspath $(BUILD)/aot-v2/fixture-compact-tb.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader --expect-tb-reject \
	  $(abspath $(BUILD)/aot-v2/fixture-compact-bad-tb.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader --expect-reject \
	  $(abspath $(BUILD)/aot-v2/fixture-bad-descriptor.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader --expect-pc-map-reject \
	  $(abspath $(BUILD)/aot-v2/fixture-bad-pc-map.so)
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-loader --expect-pc-map-reject \
	  $(abspath $(BUILD)/aot-v2/fixture-compact-bad-pc-map.so)
endif

test-aot-v2-translated: all $(BUILD)/aot-v2/liblat-aot-runtime.so.2 \
		$(BUILD)/tests/test-aot-v2-translated-module
	@test -n "$(NATIVE_IMAGE)" || \
	  { echo "usage: make test-aot-v2-translated NATIVE_IMAGE=..."; exit 2; }
	scripts/link-aot-v2-module.sh $(BUILD)/latc $(NATIVE_IMAGE) \
	  $(BUILD)/aot-v2 $(BUILD)/aot-v2/translated-module.so
	LC_ALL=C readelf -lW $(BUILD)/aot-v2/translated-module.so | \
	  awk '/ LOAD / && $$0 ~ /W/ && $$0 ~ /E/ { bad=1 } END { exit bad }'
	LC_ALL=C readelf -rW $(BUILD)/aot-v2/translated-module.so | \
	  grep -q 'lat_aot_runtime_raise_syscall'
	LD_LIBRARY_PATH=$(abspath $(BUILD)/aot-v2) \
	  $(BUILD)/tests/test-aot-v2-translated-module \
	  $(abspath $(BUILD)/aot-v2/translated-module.so) \
	  $(abspath $(NATIVE_IMAGE)) $(AOT_V2_TRANSLATED_ARGS)

test-aot-v2-pie: all $(BUILD)/tests/test-aot-v2-translated-module
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" || \
	  { echo "usage: make test-aot-v2-pie AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=..."; exit 2; }
	sh tests/test-aot-v2-pie.sh $(BUILD)/latc $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) \
	  $(BUILD)/tests/test-aot-v2-translated-module \
	  $(BUILD)/aot-v2-pie-test

test-aot-v2-runner: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" -a -n "$(NATIVE_IMAGE)" || \
	  { echo "usage: make test-aot-v2-runner AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=... NATIVE_IMAGE=..."; exit 2; }
	sh tests/test-aot-v2-runner.sh $(BUILD)/latc $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) $(NATIVE_IMAGE) \
	  $(BUILD)/aot-v2-runner-test

test-latcd-once: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" || \
	  { echo "usage: make test-latcd-once AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=..."; exit 2; }
	sh tests/test-latcd-once.sh $(BUILD)/latcd/latcd $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) \
	  $(BUILD)/latcd-once-test

test-latcd-service: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" || \
	  { echo "usage: make test-latcd-service AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=..."; exit 2; }
	sh tests/test-latcd-service.sh $(BUILD)/latcd/latcd $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) \
	  $(BUILD)/latcd-service-test

test-latcd-runner: all $(BUILD)/tests/x86-static-hello \
		$(BUILD)/tests/x86-dynamic-hello
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" || \
	  { echo "usage: make test-latcd-runner AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_ROOTFS=..."; exit 2; }
	sh tests/test-latcd-runner.sh $(BUILD)/latcd/latcd $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) \
	  $(BUILD)/tests/x86-static-hello $(BUILD)/tests/x86-dynamic-hello \
	  $(BUILD)/latcd-runner-test

test-aot-v2-real-app: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" -a -n "$(X86_APP)" || \
	  { echo "usage: make test-aot-v2-real-app AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_ROOTFS=... X86_APP=..."; exit 2; }
	sh tests/test-aot-v2-real-app.sh $(BUILD)/latcd/latcd $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) $(X86_APP) \
	  $(BUILD)/aot-v2-real-app-test

test-aot-v2-complex-apps: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" || \
	  { echo "usage: make test-aot-v2-complex-apps AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_ROOTFS=..."; exit 2; }
	sh tests/test-aot-v2-complex-apps.sh $(BUILD)/latcd/latcd $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) \
	  $(BUILD)/aot-v2-complex-apps-test

test-aot-v2-glibc-runner: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" -a -n "$(NATIVE_IMAGE)" || \
	  { echo "usage: make test-aot-v2-glibc-runner AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=... NATIVE_IMAGE=..."; exit 2; }
	sh tests/test-aot-v2-glibc-runner.sh $(BUILD)/latc $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) $(NATIVE_IMAGE) \
	  $(BUILD)/aot-v2-glibc-runner-test

test-aot-v2-signal-runner: all
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_GUEST)" -a -n "$(NATIVE_IMAGE)" || \
	  { echo "usage: make test-aot-v2-signal-runner AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_GUEST=... NATIVE_IMAGE=..."; exit 2; }
	sh tests/test-aot-v2-signal-runner.sh $(BUILD)/latc $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_GUEST) $(NATIVE_IMAGE) \
	  $(BUILD)/aot-v2-signal-runner-test

test-aot-v2-invalidation: all \
		$(BUILD)/tests/x86-aot-v2-invalidation \
		$(BUILD)/tests/x86-aot-v2-invalidation-plugin.so
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" || \
	  { echo "usage: make test-aot-v2-invalidation AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_ROOTFS=..."; exit 2; }
	sh tests/test-aot-v2-invalidation.sh $(BUILD)/latc \
	  $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) \
	  $(BUILD)/tests/x86-aot-v2-invalidation \
	  $(BUILD)/tests/x86-aot-v2-invalidation-plugin.so \
	  $(BUILD)/aot-v2-invalidation-test 30s

test-aot-v2-fork: all $(BUILD)/tests/x86-aot-v2-fork
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" || \
	  { echo "usage: make test-aot-v2-fork AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=... X86_ROOTFS=..."; exit 2; }
	sh tests/test-aot-v2-fork.sh $(BUILD)/latc $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) \
	  $(BUILD)/tests/x86-aot-v2-fork $(BUILD)/aot-v2-fork-test

test-aot-v2-session-lifecycle: all $(BUILD)/tests/x86-aot-v2-session
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" || \
	  { echo "usage: make test-aot-v2-session-lifecycle AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=..."; exit 2; }
	sh tests/test-aot-v2-session-lifecycle.sh $(BUILD)/latcd/latcd \
	  $(BUILD)/latc $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) \
	  $(BUILD)/tests/x86-aot-v2-session $(BUILD)/aot-v2-session-lifecycle-test

test-aot-v2-deferred-compile: all $(BUILD)/tests/x86-aot-v2-session
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" || \
	  { echo "usage: make test-aot-v2-deferred-compile AOT_V2_RUNNER=... AOT_V2_RUNTIME_DIR=..."; exit 2; }
	sh tests/test-aot-v2-deferred-compile.sh $(BUILD)/latcd/latcd \
	  $(BUILD)/latc $(AOT_V2_RUNNER) $(AOT_V2_RUNTIME_DIR) \
	  $(BUILD)/tests/x86-aot-v2-session $(BUILD)/aot-v2-deferred-compile-test

$(BUILD)/tests/test-native-format: tests/test-native-format.c \
		$(BUILD)/native/format/native-image.o $(BUILD)/aot-v2/common/translation-config.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/tests/test-native-constants: tests/test-native-constants.c \
		$(BUILD)/native/format/native-image.o $(BUILD)/aot-v2/common/translation-config.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

test-native-constants: all
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(TBSET)" -a -n "$(WORK)"
	python3 tests/test-native-constants.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(TBSET)" "$(WORK)"

.PHONY: test-final-provenance-export
test-final-provenance-export: all
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(TBSET)" -a -n "$(WORK)"
	python3 tests/test-final-provenance-export.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(TBSET)" "$(WORK)"

test-fwait-constants: all
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(TBSET)" -a -n "$(WORK)"
	python3 tests/test-fwait-constants.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(TBSET)" "$(WORK)"

$(BUILD)/tests/test-native-tu-plan: tests/test-native-tu-plan.c \
		$(BUILD)/native/format/native-tu-plan.o \
		$(BUILD)/native/format/native-tu-audit.o \
		$(BUILD)/native/format/native-image.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/aot-v2/common/translation-config.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/test-native-tu-extract: tests/test-native-tu-extract.c \
		$(BUILD)/native/format/native-tu-plan.o \
		$(BUILD)/native/format/native-tu-audit.o \
		$(BUILD)/native/format/native-image.o \
		$(BUILD)/aot-v2/common/tb-key-set.o \
		$(BUILD)/aot-v2/common/translation-config.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/tests/test-native-tu-audit: tests/test-native-tu-audit.c \
		$(BUILD)/native/format/native-tu-audit.o \
		$(BUILD)/native/format/native-image.o \
		$(BUILD)/aot-v2/common/translation-config.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/test-native-relocate: tests/test-native-relocate.c \
		native/runtime/relocate.c native/runtime/runtime-symbols.c \
		native/runtime/x86-linux-user.c \
		native/runtime/dispatch.c native/runtime/dispatch-x86.S
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/test-native-dispatch: tests/test-native-dispatch.c \
		native/runtime/dispatch.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/test-aot-v2-module-pack: \
		tests/test-aot-v2-module-pack.c \
		$(BUILD)/native/format/native-tu-audit.o \
		$(BUILD)/aot-v2/common/translation-config.o \
		$(BUILD)/aot-v2/compiler/module-pack.o \
		$(BUILD)/native/format/native-image.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/test-auto-config: CFLAGS += -D_GNU_SOURCE -Wwrite-strings \
-DLAT_AOT_SYSTEM_SOCKET='"/nonexistent/lat-aot-v2-test.sock"'
$(BUILD)/tests/test-auto-config: aot-v2/tests/test-auto-config.c \
		aot-v2/runtime/auto-config.c aot-v2/runtime/latcd-client.c $(BUILD)/latcd/protocol.o
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/tests/test-translation-config: aot-v2/tests/test-translation-config.c \
		aot-v2/common/translation-config.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/test-aot-v2-guest-elf-map: \
		aot-v2/tests/test-guest-elf-map.c \
		aot-v2/runtime/guest-elf-map.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/tests/test-file-digest: aot-v2/tests/test-file-digest.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/latc $(BUILD)/latcd/latcd $(addprefix $(BUILD)/tests/, \
	test-file-digest test-journal-store test-tb-key-set test-latcd-channel \
	test-latcd-coverage test-latcd-session \
	test-module-coverage \
	test-aot-v2-translated-module test-native-format test-native-constants \
	test-native-tu-plan \
	test-native-tu-extract test-native-tu-audit test-aot-v2-module-pack \
	test-aot-v2-guest-elf-map): $(FILE_DIGEST_OBJ)

$(BUILD)/tests/test-x86-linux-user: tests/test-x86-linux-user.c \
		native/runtime/x86-linux-user.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $^

$(BUILD)/tests/make-native-smoke: tests/make-native-smoke.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

$(BUILD)/tests/make-native-state-smoke: tests/make-native-state-smoke.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

$(BUILD)/tests/make-native-dispatch-smoke: tests/make-native-dispatch-smoke.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

test-native-shell: all $(BUILD)/tests/test-native-format \
		$(BUILD)/tests/make-native-smoke \
		$(BUILD)/tests/make-native-state-smoke \
		$(BUILD)/tests/make-native-dispatch-smoke
	$(BUILD)/tests/test-native-format $(BUILD)/tests/native-image
	$(BUILD)/latc mark-native-x86 $(BUILD)/tests/native-image
	scripts/link-native-shell.sh $(BUILD)/tests/native-image \
	  $(BUILD)/tests/native-shell.la64
	loongarch64-unknown-linux-gnu-readelf -h $(BUILD)/tests/native-shell.la64 | \
	  grep -q 'DYN (Position-Independent Executable file)'
	loongarch64-unknown-linux-gnu-readelf -S $(BUILD)/tests/native-shell.la64 | \
	  grep -q '.latc.image'
	! loongarch64-unknown-linux-gnu-readelf -d $(BUILD)/tests/native-shell.la64 | \
	  grep -q 'liblat.so.1'
	$(BUILD)/tests/make-native-smoke $(BUILD)/tests/native-smoke-image
	scripts/link-native-shell.sh $(BUILD)/tests/native-smoke-image \
	  $(BUILD)/tests/native-smoke.la64
	loongarch64-unknown-linux-gnu-readelf -h $(BUILD)/tests/native-smoke.la64 | \
	  grep -q 'DYN (Position-Independent Executable file)'
	$(BUILD)/tests/make-native-state-smoke \
	  $(BUILD)/tests/native-state-smoke-image
	scripts/link-native-shell.sh $(BUILD)/tests/native-state-smoke-image \
	  $(BUILD)/tests/native-state-smoke.la64
	$(BUILD)/tests/make-native-dispatch-smoke \
	  $(BUILD)/tests/native-dispatch-smoke-image
	scripts/link-native-shell.sh $(BUILD)/tests/native-dispatch-smoke-image \
	  $(BUILD)/tests/native-dispatch-smoke.la64

test-native-long-tb: all $(BUILD)/tests/x86-long-tb-exit42
	@test -n "$(RUNNER)" || \
	  { echo "usage: make test-native-long-tb RUNNER=/path/to/runner"; exit 2; }
	sh tests/test-native-long-tb.sh $(BUILD)/latc $(RUNNER) \
	  $(BUILD)/tests/x86-long-tb-exit42 $(BUILD)/native-long-tb

test-aot-v2-build-id:
	python3 tests/test-aot-v2-build-id.py

test-aot-v2-install:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_ROOTFS)" \
	  -a -n "$(X86_GUEST)" || \
	  { echo "usage: make test-aot-v2-install INSTALL_PREFIX=... X86_ROOTFS=... X86_GUEST=..."; exit 2; }
	sh tests/test-aot-v2-install.sh $(INSTALL_PREFIX) $(X86_ROOTFS) \
	  $(X86_GUEST) $(BUILD)/aot-v2-install-test

.PHONY: test-aot-v2-native-install
test-aot-v2-native-install:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_ROOTFS)" \
	  -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-aot-v2-native-install INSTALL_PREFIX=... X86_ROOTFS=... X86_GUEST=... WORK=..."; exit 2; }
	sh tests/test-aot-v2-native-install.sh \
	  $(INSTALL_PREFIX) $(X86_ROOTFS) $(X86_GUEST) $(WORK)

.PHONY: test-deploy-aot-v2-local
test-deploy-aot-v2-local:
	@test -n "$(WORK)" || { echo "usage: make test-deploy-aot-v2-local WORK=/path/to/new-workdir"; exit 2; }
	python3 tests/test-deploy-aot-v2-local.py ../.. "$(WORK)" $(if $(X86_GUEST),"$(X86_GUEST)",)

.PHONY: test-posix-lock-lifetime
test-posix-lock-lifetime: $(BUILD)/tests/test-posix-lock-lifetime
	@test -n "$(WORK)" || { echo "usage: make test-posix-lock-lifetime WORK=..."; exit 2; }
	timeout 30 $(BUILD)/tests/test-posix-lock-lifetime "$(WORK)"

$(BUILD)/tests/test-posix-lock-lifetime: tests/test-posix-lock-lifetime.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< -pthread

.PHONY: test-aot-v2-journal-fd
test-aot-v2-journal-fd:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(GUEST_DIR)" -a -n "$(WORK)" || \
	  { echo "usage: make test-aot-v2-journal-fd INSTALL_PREFIX=... GUEST_DIR=... WORK=..."; exit 2; }
	sh tests/test-aot-v2-journal-fd.sh "$(INSTALL_PREFIX)" "$(GUEST_DIR)" "$(WORK)"

.PHONY: test-aot-v2-journal-fork
test-aot-v2-journal-fork:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_ROOTFS)" -a -n "$(X86_GUEST)" \
	  -a -n "$(FIXTURE_DIR)" -a -n "$(WORK)" || \
	  { echo "usage: make test-aot-v2-journal-fork INSTALL_PREFIX=... X86_ROOTFS=... X86_GUEST=... FIXTURE_DIR=... WORK=..."; exit 2; }
	sh tests/test-aot-v2-journal-fork.sh "$(INSTALL_PREFIX)" "$(X86_ROOTFS)" \
	  "$(X86_GUEST)" "$(WORK)" 60 "$(FIXTURE_DIR)"

.PHONY: test-latcd-async-flush
test-latcd-async-flush:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-latcd-async-flush INSTALL_PREFIX=... X86_GUEST=... WORK=..."; exit 2; }
	python3 tests/test-latcd-async-flush.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)"
	python3 tests/test-latcd-async-flush.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)-deferred" --deferred

.PHONY: test-latcd-scheduler
test-latcd-scheduler:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-latcd-scheduler INSTALL_PREFIX=... X86_GUEST=... WORK=..."; exit 2; }
	python3 tests/test-latcd-scheduler.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)"

.PHONY: test-latcd-pipeline
test-latcd-pipeline:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-latcd-pipeline INSTALL_PREFIX=... X86_GUEST=... WORK=..."; exit 2; }
	python3 tests/test-latcd-pipeline.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)"

.PHONY: test-aot-v2-config-migration
test-aot-v2-config-migration:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-aot-v2-config-migration INSTALL_PREFIX=... X86_GUEST=... WORK=..."; exit 2; }
	python3 tests/test-aot-v2-config-migration.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)"

.PHONY: test-latcd-deferred-keys
test-latcd-deferred-keys:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)" -a -n "$(WORK)" || \
	  { echo "usage: make test-latcd-deferred-keys INSTALL_PREFIX=... X86_GUEST=... WORK=... [LIFETIME_GUEST=...]"; exit 2; }
	python3 tests/test-latcd-deferred-keys.py "$(INSTALL_PREFIX)" "$(X86_GUEST)" "$(WORK)" $(if $(LIFETIME_GUEST),"$(LIFETIME_GUEST)",)

clean:
	rm -rf $(BUILD)

-include $(BUILD)/compiler/latc.d \
	$(BUILD)/compiler/tbset.d \
	$(BUILD)/native/format/native-tu-plan.d \
	$(BUILD)/native/format/native-tu-audit.d \
	$(BUILD)/native/format/native-image.d \
	$(FILE_DIGEST_OBJ:.o=.d) \
	$(BUILD)/latcd/protocol.d $(BUILD)/latcd/main.d \
	$(BUILD)/aot-v2/runtime/latcd-client.d \
	$(BUILD)/aot-v2/common/tb-key-set.d \
	$(BUILD)/aot-v2/compiler/module-inspect.d \
	$(BUILD)/aot-v2/compiler/module-pack.d \
	$(BUILD)/aot-v2/runtime/elf-validate.d \
	$(BUILD)/aot-v2/runtime/registry.d \
	$(BUILD)/aot-v2/runtime/module-loader.d

.PHONY: test-invalidation-stats
test-invalidation-stats:
	python3 tests/test-normalize-invalidation-stats.py

test: test-invalidation-stats

.PHONY: test-aot-v2-thread-env
.PHONY: test-aot-v2-autostart
test-aot-v2-autostart:
	@test -n "$(INSTALL_PREFIX)" -a -n "$(X86_GUEST)"
	sh tests/test-aot-v2-autostart.sh "$(INSTALL_PREFIX)" "$(X86_GUEST)" \
	  "$$(mktemp -d "$${TMPDIR:-$$HOME/tmp}/lat-aa.XXXXXX")"

.PHONY: test-aot-v2-source-fd
test-aot-v2-source-fd:
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)" -a -n "$(AOT_V2_LATCD)"
	sh tests/test-aot-v2-source-fd.sh "$(AOT_V2_LATCD)" \
	  "$(abspath $(BUILD)/latc)" "$(AOT_V2_RUNNER)" \
	  "$(AOT_V2_RUNTIME_DIR)" "$(X86_ROOTFS)" \
	  "$(abspath $(BUILD)/aot-v2-source-fd-test)"

test-aot-v2-thread-env:
	@test -n "$(AOT_V2_RUNNER)" -a -n "$(AOT_V2_RUNTIME_DIR)" \
	  -a -n "$(X86_ROOTFS)"
	sh tests/test-aot-v2-thread-env.sh $(AOT_V2_RUNNER) \
	  $(AOT_V2_RUNTIME_DIR) $(X86_ROOTFS) \
	  $(abspath $(BUILD)/aot-v2-thread-env-test)
