//! What NETLINK_ROUTE reports about one network interface (the C++ `InterfaceView`), and the
//! IPv4 address arithmetic its messages need. Concepts: docs/os-concepts/netlink-route.md.
#![forbid(unsafe_code)]

/// Bytes of an interface name, terminating NUL included (Linux IFNAMSIZ).
pub const InterfaceNameBytes: usize = 16;
/// Bytes of an IPv4 address.
const Ipv4AddressBytes: usize = 4;
/// Bytes of an Ethernet hardware address.
pub const HardwareAddressBytes: usize = 6;

/// ARPHRD_LOOPBACK: the hardware type of `lo`.
pub(crate) const LoopbackHardwareType: u16 = 772;
/// IFF_BROADCAST: the link has a broadcast address.
pub(crate) const BroadcastInterfaceFlag: u32 = 0x2;
/// IFF_LOWER_UP: the driver reports carrier.
pub(crate) const LowerUpInterfaceFlag: u32 = 0x10000;

/// An IPv4 address or netmask as Brook stores it: a u32 whose bytes in memory are in network
/// order, so `10.0.2.15` is the word whose first byte is 10.
#[repr(transparent)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Ipv4Address(u32);

impl Ipv4Address {
    pub(crate) const Unspecified: Self = Self(0);

    pub const fn from_network_order_word(word: u32) -> Self {
        Self(word)
    }

    pub const fn network_order_word(self) -> u32 {
        self.0
    }

    /// The four bytes as they go on the wire.
    pub const fn octets(self) -> [u8; Ipv4AddressBytes] {
        self.0.to_ne_bytes()
    }

    pub const fn is_unspecified(self) -> bool {
        self.0 == 0
    }

    /// The network part: the address with the host bits of `netmask` cleared.
    pub const fn network(self, netmask: Self) -> Self {
        Self(self.0 & netmask.0)
    }

    /// The subnet's broadcast address: the address with the host bits of `netmask` set.
    pub const fn broadcast(self, netmask: Self) -> Self {
        Self(self.0 | !netmask.0)
    }

    /// The prefix length of a netmask: its set bits, wherever they are. A netmask with a gap
    /// counts every set bit, as the C++ did; it never counted a leading run.
    pub const fn prefix_length(self) -> u8 {
        // At most 32, so it fits.
        self.0.count_ones() as u8
    }
}

/// One interface as the reply encoders see it.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RouteInterface {
    pub index: u32,
    /// IFF_* flags.
    pub flags: u32,
    pub mtu: u32,
    pub address: Ipv4Address,
    pub netmask: Ipv4Address,
    /// The default gateway on this interface, or unspecified.
    pub gateway: Ipv4Address,
    /// ARPHRD_* type.
    pub hardware_type: u16,
    pub hardware_address: [u8; HardwareAddressBytes],
    /// NUL padded; the kernel's names are at most 15 bytes, so the last byte is NUL.
    pub name: [u8; InterfaceNameBytes],
    /// RFC 2863 operational state (IF_OPER_*): 0 unknown, 2 down, 6 up.
    pub operational_state: u8,
    /// The address came from DHCP rather than static setup.
    pub dynamic: bool,
}

impl RouteInterface {
    pub fn is_loopback(&self) -> bool {
        self.hardware_type == LoopbackHardwareType
    }

    pub fn has_broadcast(&self) -> bool {
        self.flags & BroadcastInterfaceFlag != 0
    }

    pub fn has_carrier(&self) -> bool {
        self.flags & LowerUpInterfaceFlag != 0
    }

    /// The name attribute's payload: the bytes before the first NUL, at most 15 of them, and
    /// the byte after them. That last byte is the NUL, or the 16th name byte when the first 15
    /// have none; the C++ sent it either way.
    pub fn name_attribute(&self) -> &[u8] {
        terminated_name(&self.name)
    }
}

/// The C++ `nameLength`: a name's bytes up to its NUL, at most 15, plus one more byte.
pub fn terminated_name(name: &[u8; InterfaceNameBytes]) -> &[u8] {
    let longest = InterfaceNameBytes - 1;
    let length = name
        .iter()
        .take(longest)
        .position(|&byte| byte == 0)
        .unwrap_or(longest);
    // length <= 15, so length + 1 <= 16 is inside the array.
    name.get(..=length).unwrap_or(name)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn name(text: &[u8]) -> [u8; InterfaceNameBytes] {
        let mut bytes = [0; InterfaceNameBytes];
        bytes[..text.len()].copy_from_slice(text);
        bytes
    }

    #[test]
    fn address_arithmetic_works_on_network_order_words() {
        assert_eq!(
            core::mem::size_of::<Ipv4Address>(),
            core::mem::size_of::<u32>()
        );
        assert_eq!(
            core::mem::align_of::<Ipv4Address>(),
            core::mem::align_of::<u32>()
        );
        let address = Ipv4Address::from_network_order_word(0x0f02_000a);
        let netmask = Ipv4Address::from_network_order_word(0x00ff_ffff);
        assert_eq!(address.octets(), 0x0f02_000au32.to_ne_bytes());
        assert_eq!(address.network_order_word(), 0x0f02_000a);
        assert_eq!(address.network(netmask).network_order_word(), 0x0002_000a);
        assert_eq!(address.broadcast(netmask).network_order_word(), 0xff02_000a);
        assert!(!address.is_unspecified());
        assert!(Ipv4Address::Unspecified.is_unspecified());
        assert_eq!(Ipv4Address::default(), Ipv4Address::Unspecified);
    }

    #[test]
    fn prefix_length_counts_every_set_bit() {
        let mask = Ipv4Address::from_network_order_word;
        assert_eq!(mask(0).prefix_length(), 0);
        assert_eq!(mask(0xff).prefix_length(), 8);
        assert_eq!(mask(0x00ff_ffff).prefix_length(), 24);
        assert_eq!(mask(u32::MAX).prefix_length(), 32);
        // A mask with a gap still counts all its bits.
        assert_eq!(mask(0x0100_00ff).prefix_length(), 9);
    }

    #[test]
    fn terminated_name_includes_one_byte_past_the_text() {
        assert_eq!(terminated_name(&name(b"lo")), b"lo\0");
        assert_eq!(terminated_name(&name(b"")), b"\0");
        assert_eq!(
            terminated_name(&name(b"long-interfacex")),
            b"long-interfacex\0"
        );
        // Sixteen bytes and no NUL: the 16th byte is sent in the NUL's place, as in the C++.
        assert_eq!(
            terminated_name(&name(b"0123456789abcdef")),
            b"0123456789abcdef"
        );
    }

    #[test]
    fn interface_predicates_read_flags_and_type() {
        let interface = RouteInterface {
            flags: BroadcastInterfaceFlag | LowerUpInterfaceFlag,
            hardware_type: LoopbackHardwareType,
            name: name(b"eth0"),
            ..RouteInterface::default()
        };
        assert!(interface.is_loopback());
        assert!(interface.has_broadcast());
        assert!(interface.has_carrier());
        assert_eq!(interface.name_attribute(), b"eth0\0");
        let plain = RouteInterface {
            hardware_type: 1,
            ..RouteInterface::default()
        };
        assert!(!plain.is_loopback());
        assert!(!plain.has_broadcast());
        assert!(!plain.has_carrier());
    }
}
