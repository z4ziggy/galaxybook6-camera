# SmartSens SC200PC webcam driver for the Samsung Galaxy Book6 (Intel IPU7)
#
#   make                  build for the running kernel (KVER=... for another)
#   sudo make install     install via DKMS for all kernels + libcamera tuning
#   sudo make uninstall   remove everything, restoring the stock ipu-bridge

# The module list lives in Kbuild (kbuild prefers it over this file).

NAME    := galaxybook6-camera
VERSION := $(shell sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' dkms.conf)
KVER    ?= $(shell uname -r)
KDIR    ?= /lib/modules/$(KVER)/build
TUNING  := /etc/libcamera/ipa/simple/sc200pc.yaml
APT_DEPS := dkms curl libcamera-tools libcamera-ipa gstreamer1.0-libcamera \
	    pipewire-libcamera
DNF_DEPS := dkms curl kernel-devel-$(KVER) libcamera-tools libcamera-ipa \
	    libcamera-gstreamer pipewire-plugin-libcamera

# Kernels built with clang (e.g. XanMod) need LLVM=1
CLANG := $(if $(shell grep -s '^CONFIG_CC_IS_CLANG=y' $(KDIR)/.config),LLVM=1)

# ipu-bridge.c is not part of the kernel headers: fetch the matching upstream
# source (tag vX.Y.Z, falling back to vX.Y) and add the SC200PC entry.
KMM    := $(shell echo $(KVER) | sed -E 's/^([0-9]+\.[0-9]+).*/\1/')
KPATCH := $(shell echo $(KVER) | sed -nE 's/^[0-9]+\.[0-9]+\.([1-9][0-9]*).*/\1/p')
TAGS   := $(if $(KPATCH),v$(KMM).$(KPATCH)) v$(KMM)
URL    := https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/plain/drivers/media/pci/intel/ipu-bridge.c?h=
ENTRY  := \t/* SmartSens SC200PC (Samsung Galaxy Book6) */\n\tIPU_SENSOR_CONFIG("SSLC2000", 1, 390000000),

.PHONY: all ipu-bridge.c install uninstall uninstall-dkms clean

all: ipu-bridge.c
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(CLANG) modules

ipu-bridge.c:
	@set -e; mkdir -p bridge-src; src=; \
	for tag in $(TAGS); do \
		f=bridge-src/ipu-bridge-$$tag.c; \
		[ -s $$f ] || curl -fsSL -o $$f '$(URL)'$$tag || rm -f $$f; \
		if [ -s $$f ]; then src=$$f; break; fi; \
	done; \
	[ -n "$$src" ] || { echo "cannot fetch ipu-bridge.c for $(KVER) (tried: $(TAGS))" >&2; exit 1; }; \
	if grep -q '"SSLC2000"' $$src; then cp $$src $@; \
	else sed 's|\(ipu_supported_sensors\[\] = {\)|\1\n$(ENTRY)|' $$src > $@; \
	     grep -q '"SSLC2000"' $@; fi

install:
	@[ "$$(id -u)" = 0 ] || { echo "Run: sudo make install" >&2; exit 1; }
	@other=$$(grep -lE 'BUILT_MODULE_NAME\[[0-9]+\]="(ipu[-_]bridge|sc200pc)"' \
		/usr/src/*/dkms.conf 2>/dev/null | grep -v '/$(NAME)-'); \
	if [ -n "$$other" ] && [ -z "$(FORCE)" ]; then \
		echo "Another DKMS package also installs ipu-bridge or sc200pc:" >&2; \
		echo "$$other" | sed 's|^|  |' >&2; \
		echo "Remove it first (or run: sudo make install FORCE=1)." >&2; \
		exit 1; \
	fi
	if command -v apt-get >/dev/null; then apt-get install -y $(APT_DEPS); \
	elif command -v dnf >/dev/null; then dnf install -y $(DNF_DEPS); \
	else echo "Install dkms, kernel headers, libcamera and its PipeWire plugin manually."; fi
	$(MAKE) uninstall-dkms
	mkdir -p /usr/src/$(NAME)-$(VERSION)
	cp dkms.conf Kbuild Makefile sc200pc.c regs.inc /usr/src/$(NAME)-$(VERSION)/
	dkms add $(NAME)/$(VERSION)
	@for k in /lib/modules/*; do \
		[ -e $$k/build/Makefile ] || continue; \
		dkms install $(NAME)/$(VERSION) -k $${k##*/} || \
			echo "WARNING: build failed for $${k##*/}"; \
	done
	install -Dm644 libcamera/sc200pc.yaml $(TUNING)
	@echo "Done. Reboot to activate the camera."

uninstall: uninstall-dkms
	rm -f $(TUNING)
	@echo "Removed. Reboot to unload the modules."

uninstall-dkms:
	@[ "$$(id -u)" = 0 ] || { echo "Run: sudo make uninstall" >&2; exit 1; }
	@for v in $$(dkms status -m $(NAME) 2>/dev/null | sed -n 's|^[^/]*/\([^,:]*\).*|\1|p' | sort -u); do \
		dkms remove $(NAME)/$$v --all || true; \
		rm -rf /usr/src/$(NAME)-$$v; \
	done

clean:
	rm -rf *.o .*.o *.ko *.mod *.mod.c .*.cmd modules.order Module.symvers \
		ipu-bridge.c bridge-src
