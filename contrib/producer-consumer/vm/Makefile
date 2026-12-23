# POSIX sh only: /bin/bash does not exist on NixOS, and nothing here needs it.
include versions.env
export

BASE := ubuntu-base.img
DISK := ubuntu-dev.qcow2
SEED := seed.img

QEMU := ../../../build/qemu-system-x86_64

.PHONY: all download seed run clean reset

all: download seed

download:
	test -f "$(BASE)" || \
	  curl -fL "$(UBUNTU_IMAGE_URL)" -o "$(BASE)"

seed:
	cloud-localds "$(SEED)" user-data meta-data

run: all
	@if [ ! -f "$(DISK)" ]; then \
	  qemu-img create -f qcow2 -F qcow2 \
	    -b "$(BASE)" "$(DISK)" 30G; \
	fi
	$(QEMU) \
          -machine q35,accel=kvm \
	  -enable-kvm \
	  -nographic \
	  -cpu host,tsc-frequency=3792873000 \
	  -m 2048 \
	  -smp 2 \
          -device hc-consumer \
	  -net user -net nic \
	  -global isa-fdc.fdtypeA=none \
	  -drive file="$(DISK)",index=0,if=virtio,format=qcow2,media=disk \
	  -drive file="$(SEED)",index=1,if=virtio,format=raw,media=cdrom

clean:
	rm -f "$(DISK)" "$(SEED)"

# Re-create the overlay from the base image so the next boot is a first
# boot for cloud-init: once-per-instance modules (packages, runcmd, ...) run
# end-to-end and the guest converges to the user-data state. Keeps base +
# seed. Use when user-data or meta-data changed and a full re-run is wanted.
reset: clean
