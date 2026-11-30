AS      = as --32
CC      = gcc
LD      = ld -m elf_i386 --no-warn-rwx-segments
OBJCOPY = objcopy

BASE_VERSION := $(shell tr -d '\r\n ' < VERSION)
VER_PARTS    := $(subst ., ,$(BASE_VERSION))
VER_MAJOR    := $(word 1,$(VER_PARTS))
VER_MINOR    := $(word 2,$(VER_PARTS))
VER_PATCH    := $(word 3,$(VER_PARTS))
S3_API_VERSION ?= 1
VER_STR ?= $(shell sh -c 'base="$(BASE_VERSION)"; if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then dirty=""; [ -n "$$(git status --porcelain 2>/dev/null)" ] && dirty="-dirty"; tag="$$(git describe --tags --exact-match --match "v*" 2>/dev/null || true)"; sha="$$(git rev-parse --short=7 HEAD 2>/dev/null || true)"; if [ "$$tag" = "v$$base" ]; then printf "%s%s" "$$base" "$$dirty"; elif [ -n "$$sha" ]; then printf "%s+g%s%s" "$$base" "$$sha" "$$dirty"; else printf "%s%s" "$$base" "$$dirty"; fi; else printf "%s" "$$base"; fi')

VERSION_CFLAGS = -DS3_VER_MAJOR=$(VER_MAJOR)u -DS3_VER_MINOR=$(VER_MINOR)u \
                 -DS3_VER_PATCH=$(VER_PATCH)u -DS3_API_VERSION=$(S3_API_VERSION)u \
                 -DS3_VER_STR=\"$(VER_STR)\"
AS_VER_FLAGS   = --defsym S3_VER_MAJOR=$(VER_MAJOR) --defsym S3_VER_MINOR=$(VER_MINOR)

COM_CFLAGS = -m16 -Oz -mpreferred-stack-boundary=2 -Wall -Wextra -march=i586 -ffreestanding -fno-pic -fno-pie \
             -fno-stack-protector -fno-asynchronous-unwind-tables \
             -ffunction-sections -fdata-sections -nostdlib $(VERSION_CFLAGS)

# Override TOOLCHAIN=/path/to/mingw-prefix to use a custom i686-w64-mingw32 tree
# (either <prefix>/bin or <prefix>/usr/bin), or leave unset to use cross-tools in PATH.
# You can also override MINGW_CC, MINGW_AS, and MINGW_INC directly.
TOOLCHAIN ?=
ifdef TOOLCHAIN
TOOLCHAIN_ROOT := $(if $(wildcard $(TOOLCHAIN)/usr/bin/i686-w64-mingw32-*),$(TOOLCHAIN)/usr,$(TOOLCHAIN))
MINGW_AS  ?= $(TOOLCHAIN_ROOT)/bin/i686-w64-mingw32-as
MINGW_CC_FOUND := $(firstword $(wildcard $(TOOLCHAIN_ROOT)/bin/i686-w64-mingw32-gcc $(TOOLCHAIN_ROOT)/bin/i686-w64-mingw32-gcc-win32))
MINGW_CC  ?= $(if $(MINGW_CC_FOUND),$(MINGW_CC_FOUND),$(TOOLCHAIN_ROOT)/bin/i686-w64-mingw32-gcc)
MINGW_INC ?= $(addprefix -isystem ,$(wildcard $(TOOLCHAIN_ROOT)/lib/gcc/i686-w64-mingw32/*/include $(TOOLCHAIN_ROOT)/i686-w64-mingw32/include))
else
MINGW_AS  ?= i686-w64-mingw32-as
MINGW_CC  ?= i686-w64-mingw32-gcc
MINGW_INC ?=
endif

JLM_CFLAGS = -O2 -Wall -Wextra -march=i586 -mno-mmx -mno-sse -mno-80387 \
             -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables \
             -mno-stack-arg-probe $(MINGW_INC) $(VERSION_CFLAGS)
JLM_LDFLAGS = -shared -nostdlib -Wl,-s -Wl,--subsystem,native -Wl,-e,_DllMain@12 \
              -Wl,--enable-stdcall-fixup -Wl,--kill-at

BUILD   = build
RELEASE_ZIP = $(BUILD)/s3s2scal-$(VER_STR).zip

all: $(BUILD)/S3S2SCAL.DLL $(BUILD)/S3S2SCAL.COM $(BUILD)/S3S2DEMO.COM $(BUILD)/S3S2TEST.COM $(BUILD)/S3S2MARK.COM $(BUILD)/S3FPEXP.COM

$(BUILD)/jlm_stubs.o: src/jlm_stubs.S VERSION | $(BUILD)
	$(MINGW_AS) --32 $(AS_VER_FLAGS) $< -o $@

$(BUILD)/scaler_simd.o: src/scaler_simd.S | $(BUILD)
	$(MINGW_AS) --32 $< -o $@

$(BUILD)/jlm_main.o: src/jlm_main.c src/vga_virt.h src/hw_backend.h src/cmd_parse.h src/version.h VERSION | $(BUILD)
	$(MINGW_CC) $(JLM_CFLAGS) -c $< -o $@

$(BUILD)/hw_savage_s2.o: src/hw_savage_s2.c src/vga_virt.h src/hw_backend.h src/cmd_parse.h | $(BUILD)
	$(MINGW_CC) $(JLM_CFLAGS) -c $< -o $@

$(BUILD)/hw_ct_hiqv.o: src/hw_ct_hiqv.c src/hw_backend.h src/cmd_parse.h | $(BUILD)
	$(MINGW_CC) $(JLM_CFLAGS) -c $< -o $@

$(BUILD)/scaler_cpu.o: src/scaler_cpu.c src/vga_virt.h src/hw_backend.h src/cmd_parse.h | $(BUILD)
	$(MINGW_CC) $(JLM_CFLAGS) -c $< -o $@

$(BUILD)/vga_virt.o: src/vga_virt.c src/vga_virt.h src/hw_backend.h src/cmd_parse.h | $(BUILD)
	$(MINGW_CC) $(JLM_CFLAGS) -c $< -o $@

$(BUILD)/S3S2SCAL.DLL: $(BUILD)/jlm_stubs.o $(BUILD)/scaler_simd.o $(BUILD)/jlm_main.o $(BUILD)/hw_savage_s2.o $(BUILD)/hw_ct_hiqv.o $(BUILD)/scaler_cpu.o $(BUILD)/vga_virt.o src/jlm.def
	$(MINGW_CC) $(JLM_LDFLAGS) $(BUILD)/jlm_stubs.o $(BUILD)/scaler_simd.o $(BUILD)/jlm_main.o $(BUILD)/hw_savage_s2.o $(BUILD)/hw_ct_hiqv.o $(BUILD)/scaler_cpu.o $(BUILD)/vga_virt.o src/jlm.def -o $@
	python3 tools/pe2px.py $@ $(VER_MAJOR) $(VER_MINOR)
	@ls -l $@

$(BUILD)/com16_rt.o: src/com16_rt.S | $(BUILD)
	$(AS) $< -o $@

$(BUILD)/s3s2scal_c.o: src/s3s2scal_main.c src/com16_rt.h src/cmd_parse.h src/version.h VERSION | $(BUILD)
	$(CC) $(COM_CFLAGS) -c $< -o $@

$(BUILD)/S3S2SCAL.COM: $(BUILD)/com16_rt.o $(BUILD)/s3s2scal_c.o src/com16.ld | $(BUILD)
	$(LD) -T src/com16.ld --gc-sections $(BUILD)/com16_rt.o $(BUILD)/s3s2scal_c.o -o $(BUILD)/s3s2scal.elf
	$(OBJCOPY) -O binary $(BUILD)/s3s2scal.elf $@
	@ls -l $@

$(BUILD)/s3s2demo_c.o: src/s3s2demo_main.c src/com16_rt.h src/cmd_parse.h src/version.h VERSION | $(BUILD)
	$(CC) $(COM_CFLAGS) -c $< -o $@

$(BUILD)/S3S2DEMO.COM: $(BUILD)/com16_rt.o $(BUILD)/s3s2demo_c.o src/com16.ld | $(BUILD)
	$(LD) -T src/com16.ld --gc-sections $(BUILD)/com16_rt.o $(BUILD)/s3s2demo_c.o -o $(BUILD)/s3s2demo.elf
	$(OBJCOPY) -O binary $(BUILD)/s3s2demo.elf $@
	@ls -l $@

$(BUILD)/s3s2test_c.o: src/s3s2test_main.c src/com16_rt.h src/cmd_parse.h src/version.h VERSION | $(BUILD)
	$(CC) $(COM_CFLAGS) -c $< -o $@

$(BUILD)/S3S2TEST.COM: $(BUILD)/com16_rt.o $(BUILD)/s3s2test_c.o src/com16.ld | $(BUILD)
	$(LD) -T src/com16.ld --gc-sections $(BUILD)/com16_rt.o $(BUILD)/s3s2test_c.o -o $(BUILD)/s3s2test.elf
	$(OBJCOPY) -O binary $(BUILD)/s3s2test.elf $@
	@ls -l $@

$(BUILD)/s3s2mark_c.o: src/s3s2mark_main.c src/com16_rt.h src/cmd_parse.h src/version.h VERSION | $(BUILD)
	$(CC) $(COM_CFLAGS) -c $< -o $@

$(BUILD)/S3S2MARK.COM: $(BUILD)/com16_rt.o $(BUILD)/s3s2mark_c.o src/com16.ld | $(BUILD)
	$(LD) -T src/com16.ld --gc-sections $(BUILD)/com16_rt.o $(BUILD)/s3s2mark_c.o -o $(BUILD)/s3s2mark.elf
	$(OBJCOPY) -O binary $(BUILD)/s3s2mark.elf $@
	@ls -l $@

$(BUILD)/s3fpexp_c.o: src/s3fpexp_main.c src/com16_rt.h src/version.h VERSION | $(BUILD)
	$(CC) $(COM_CFLAGS) -c $< -o $@

$(BUILD)/S3FPEXP.COM: $(BUILD)/com16_rt.o $(BUILD)/s3fpexp_c.o src/com16.ld | $(BUILD)
	$(LD) -T src/com16.ld --gc-sections $(BUILD)/com16_rt.o $(BUILD)/s3fpexp_c.o -o $(BUILD)/s3fpexp.elf
	$(OBJCOPY) -O binary $(BUILD)/s3fpexp.elf $@
	@ls -l $@

release: all
	python3 -c 'import hashlib, os, zipfile; \
		zpath = "$(RELEASE_ZIP)"; \
		files = [ \
			("$(BUILD)/S3S2SCAL.DLL", "S3S2SCAL.DLL"), \
			("$(BUILD)/S3S2SCAL.COM", "S3S2SCAL.COM"), \
			("$(BUILD)/S3S2DEMO.COM", "S3S2DEMO.COM"), \
			("$(BUILD)/S3S2TEST.COM", "S3S2TEST.COM"), \
			("$(BUILD)/S3S2MARK.COM", "S3S2MARK.COM"), \
			("$(BUILD)/S3FPEXP.COM",  "S3FPEXP.COM"), \
			("README.md",             "README.md"), \
			("LICENSE",               "LICENSE"), \
			("docs/USER_GUIDE.md",    "docs/USER_GUIDE.md"), \
		]; \
		zf = zipfile.ZipFile(zpath, "w", compression=zipfile.ZIP_DEFLATED); \
		[zf.write(src, arc) for src, arc in files]; \
		zf.close(); \
		h = hashlib.sha256(open(zpath, "rb").read()).hexdigest(); \
		open(zpath + ".sha256", "w").write(f"{h}  {os.path.basename(zpath)}\n"); \
		print(f"Packaged {zpath} (sha256={h})")'

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

.PHONY: all clean release
