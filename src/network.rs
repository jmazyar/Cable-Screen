use if_addrs::{IfAddr, IfOperStatus};
use std::{fmt, net::Ipv4Addr};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Adapter {
    pub name: String,
    pub address: Ipv4Addr,
    mask: Ipv4Addr,
    #[cfg(windows)]
    index: Option<u32>,
}

impl fmt::Display for Adapter {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(out, "{} ({})", self.name, self.address)
    }
}

pub fn adapters() -> Vec<Adapter> {
    let mut list: Vec<_> = if_addrs::get_if_addrs()
        .unwrap_or_default()
        .into_iter()
        .filter_map(|interface| {
            let IfAddr::V4(ip) = interface.addr else {
                return None;
            };
            if interface.oper_status != IfOperStatus::Up
                || ip.ip.is_loopback()
                || matches!(interface.name.as_str(), "lo" | "lo0")
            {
                return None;
            }
            Some(Adapter {
                name: interface.name,
                address: ip.ip,
                mask: ip.netmask,
                #[cfg(windows)]
                index: interface.index,
            })
        })
        .collect();
    list.sort_by(|a, b| (&a.name, a.address).cmp(&(&b.name, b.address)));
    list.dedup();
    list.push(Adapter {
        name: "Loopback".into(),
        address: Ipv4Addr::LOCALHOST,
        mask: Ipv4Addr::UNSPECIFIED,
        #[cfg(windows)]
        index: None,
    });
    list
}

pub fn viewer_candidates(adapter: &Adapter) -> Vec<Ipv4Addr> {
    if adapter.mask.is_unspecified() {
        return vec![];
    }
    #[cfg(target_os = "linux")]
    let neighbors = std::fs::read_to_string("/proc/net/arp")
        .unwrap_or_default()
        .lines()
        .skip(1)
        .filter_map(|line| {
            let fields: Vec<_> = line.split_whitespace().collect();
            let [ip, _, flags, _, _, interface] = fields.as_slice() else {
                return None;
            };
            let flags = u8::from_str_radix(flags.trim_start_matches("0x"), 16).ok()?;
            if *interface == adapter.name && flags & 2 != 0 && flags & 8 == 0 {
                ip.parse().ok()
            } else {
                None
            }
        })
        .collect::<Vec<Ipv4Addr>>();
    #[cfg(target_os = "macos")]
    let neighbors: Vec<Ipv4Addr> = std::process::Command::new("/usr/sbin/arp")
        .args(["-an", "-i", &adapter.name])
        .output()
        .ok()
        .filter(|output| output.status.success())
        .map(|output| {
            String::from_utf8_lossy(&output.stdout)
                .lines()
                .filter_map(|line| {
                    let fields: Vec<_> = line.split_whitespace().collect();
                    let [_, ip, "at", mac, "on", interface, ..] = fields.as_slice() else {
                        return None;
                    };
                    if *interface == adapter.name && mac.contains(':') {
                        ip.trim_start_matches('(')
                            .trim_end_matches(')')
                            .parse()
                            .ok()
                    } else {
                        None
                    }
                })
                .collect()
        })
        .unwrap_or_default();
    #[cfg(windows)]
    let neighbors = adapter
        .index
        .map(crate::windows::neighbors)
        .unwrap_or_default();

    let mask = u32::from(adapter.mask);
    let network = u32::from(adapter.address) & mask;
    let mut candidates: Vec<_> = neighbors
        .into_iter()
        .filter(|ip| {
            let address = u32::from(*ip);
            address & mask == network
                && *ip != adapter.address
                && !ip.is_loopback()
                && !ip.is_multicast()
                && !ip.is_unspecified()
                && !ip.is_broadcast()
                && (mask >= 0xfffffffe || (address != network && address != network | !mask))
        })
        .collect();
    candidates.sort_unstable();
    candidates.dedup();
    candidates
}
