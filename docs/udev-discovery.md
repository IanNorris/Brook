# Device discovery for libudev

Brook publishes DRM render nodes and FIDO hidraw interfaces in a read-only
sysfs metadata filesystem. Both device classes share the udev database and
event publisher. DRM reuses the PCI inventory from the render-node shim.
FIDO uses the same VID, PID, descriptor, and generation as the hidraw
character device. The HID name and physical path identify the Brook interface
for the current boot.

The publisher creates a complete device directory and database record
before linking the class entry and sending an add event. It removes those
entries before sending the matching remove event. An unplugged device's
old identifier stays distinct from a replacement with the same hidraw name.

Stock libudev processes initialized devices through `/run/udev/data` and
reads notifications from NETLINK_KOBJECT_UEVENT group 2 in the initial
network namespace. The `/run/udev/control` presence marker enables that
subscription. The socket accepts only kernel-published events and supports
the classic BPF instructions libudev emits for its monitor filters.

The FIDO character nodes use the existing UID 1000 ownership and mode
0600. The read-only metadata supplies the descriptor and identity.

The acceptance test links `src/tests/test_udev_discovery/guest.c` against
the guest profile's glibc and stock libudev. Run
`scripts/test_udev_discovery_qemu.py` with a disposable USB-system set and
store, the exact kernel and virtio GPU module, the guest test ELF, a fixture
operator seed, and a QEMU that supports both virgl and u2f-emulated.
It checks a DRM device and the add, remove and re-add of an ephemeral FIDO
authenticator with a filtered libudev monitor.
