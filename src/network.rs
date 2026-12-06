use if_addrs::{IfAddr, IfOperStatus};
use std::{fmt, net::Ipv4Addr};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Adapter {
    pub name: String,
    label: Option<String>,
    pub address: Ipv4Addr,
    mask: Ipv4Addr,
    preferred: bool,
    #[cfg(windows)]
    index: Option<u32>,
}

impl fmt::Display for Adapter {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        let name = self.label.as_deref().unwrap_or(&self.name);
        if self.address.is_unspecified() {
            write!(out, "{name} (no IPv4 address)")
        } else {
            write!(out, "{name} ({})", self.address)
        }
    }
}

impl Adapter {
    fn without_ipv4(name: String) -> Self {
        Self {
            name,
            label: None,
            address: Ipv4Addr::UNSPECIFIED,
            mask: Ipv4Addr::UNSPECIFIED,
            preferred: false,
            #[cfg(windows)]
            index: None,
        }
    }

    pub fn same_interface(&self, other: &Self) -> bool {
        #[cfg(windows)]
        if let (Some(a), Some(b)) = (self.index, other.index) {
            if a == b {
                return true;
            }
        }
        self.name == other.name
    }
}

fn from_interfaces(interfaces: Vec<if_addrs::Interface>) -> Vec<Adapter> {
    let mut list = Vec::new();
    for interface in interfaces {
        if interface.is_loopback() || matches!(interface.name.as_str(), "lo" | "lo0") {
            continue;
        }
        let mut adapter = Adapter::without_ipv4(interface.name);
        if let IfAddr::V4(ip) = interface.addr
            && !ip.ip.is_unspecified()
            && !ip.ip.is_broadcast()
            && !ip.ip.is_multicast()
        {
            adapter.address = ip.ip;
            // Windows can return a host-route prefix before the subnet prefix.
            // Use the unicast address's on-link prefix for neighbor discovery.
            adapter.mask = Ipv4Addr::from(
                u32::MAX
                    .checked_shl(32u32.saturating_sub(u32::from(ip.prefixlen)))
                    .unwrap_or(0),
            );
            adapter.preferred = interface.oper_status == IfOperStatus::Up;
            #[cfg(windows)]
            {
                adapter.index = interface.index;
            }
        }
        if !list.iter().any(|entry: &Adapter| {
            entry.same_interface(&adapter) && entry.address == adapter.address
        }) {
            list.push(adapter);
        }
    }
    let configured: Vec<_> = list
        .iter()
        .filter(|adapter| !adapter.address.is_unspecified())
        .cloned()
        .collect();
    list.retain(|adapter| {
        !adapter.address.is_unspecified()
            || !configured.iter().any(|entry| entry.same_interface(adapter))
    });
    list
}

pub fn adapters() -> Vec<Adapter> {
    let mut list = from_interfaces(if_addrs::get_if_addrs().unwrap_or_default());
    #[cfg(windows)]
    for (index, alias, description) in crate::windows::network_interfaces() {
        let detail = description.to_ascii_lowercase();
        let cable = detail.contains("thunderbolt") || detail.contains("usb4");
        let label =
            if cable && !alias.to_ascii_lowercase().contains(&detail) && alias != description {
                Some(format!("{alias} · {description}"))
            } else {
                None
            };
        let mut found = false;
        for entry in &mut list {
            if entry.index == Some(index) || entry.name == alias {
                entry.label.clone_from(&label);
                found = true;
            }
        }
        if !found {
            let mut adapter = Adapter::without_ipv4(alias);
            adapter.index = Some(index);
            adapter.label = label;
            list.push(adapter);
        }
    }
    #[cfg(target_os = "macos")]
    for (name, port) in mac_hardware_ports() {
        let label = format!("{port} · {name}");
        let mut found = false;
        for adapter in &mut list {
            if adapter.name == name {
                adapter.label = Some(label.clone());
                found = true;
            }
        }
        if !found && port.to_ascii_lowercase().contains("thunderbolt bridge") {
            let mut adapter = Adapter::without_ipv4(name);
            adapter.label = Some(label);
            list.push(adapter);
        }
    }
    #[cfg(target_os = "linux")]
    if let Ok(interfaces) = std::fs::read_dir("/sys/class/net") {
        for entry in interfaces.flatten() {
            if let Ok(name) = entry.file_name().into_string()
                && name.starts_with("thunderbolt")
                && !list.iter().any(|adapter| adapter.name == name)
            {
                list.push(Adapter::without_ipv4(name));
            }
        }
    }
    list.sort_by(|a, b| {
        (a.address.is_unspecified(), !a.preferred, &a.name, a.address).cmp(&(
            b.address.is_unspecified(),
            !b.preferred,
            &b.name,
            b.address,
        ))
    });
    list.push(Adapter {
        address: Ipv4Addr::LOCALHOST,
        ..Adapter::without_ipv4("Loopback".into())
    });
    list
}

#[cfg(target_os = "macos")]
fn mac_hardware_ports() -> Vec<(String, String)> {
    let Ok(result) = std::process::Command::new("/usr/sbin/networksetup")
        .arg("-listallhardwareports")
        .env("LC_ALL", "C")
        .output()
    else {
        return vec![];
    };
    if !result.status.success() {
        return vec![];
    }
    let output = String::from_utf8_lossy(&result.stdout);
    output
        .lines()
        .zip(output.lines().skip(1))
        .filter_map(|(port, device)| {
            Some((
                device.strip_prefix("Device: ")?.trim().to_owned(),
                port.strip_prefix("Hardware Port: ")?.trim().to_owned(),
            ))
        })
        .collect()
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

#[cfg(test)]
mod tests {
    use super::*;
    use if_addrs::{Ifv4Addr, Ifv6Addr, Interface};
    use std::net::Ipv6Addr;

    fn interface(name: &str, addr: IfAddr, status: IfOperStatus) -> Interface {
        Interface {
            name: name.into(),
            addr,
            index: Some(12),
            oper_status: status,
            is_p2p: false,
            #[cfg(windows)]
            adapter_name: name.into(),
        }
    }

    #[test]
    fn keeps_addressed_thunderbolt_when_link_status_is_unknown() {
        let address = Ipv4Addr::new(169, 254, 44, 8);
        let link_local_v4 = IfAddr::V4(Ifv4Addr {
            ip: address,
            netmask: Ipv4Addr::BROADCAST,
            prefixlen: 16,
            broadcast: None,
        });
        let link_local_v6 = IfAddr::V6(Ifv6Addr {
            ip: "fe80::12".parse().unwrap(),
            netmask: Ipv6Addr::UNSPECIFIED,
            prefixlen: 64,
            broadcast: None,
        });
        let without_address = from_interfaces(vec![interface(
            "bridge0",
            link_local_v6.clone(),
            IfOperStatus::Unknown,
        )]);
        assert_eq!(without_address.len(), 1);
        assert!(without_address[0].address.is_unspecified());
        let configured = from_interfaces(vec![
            interface("bridge0", link_local_v6, IfOperStatus::Unknown),
            interface("bridge0", link_local_v4, IfOperStatus::Unknown),
        ]);
        assert_eq!(configured.len(), 1);
        assert_eq!(configured[0].address, address);
        assert_eq!(configured[0].mask, Ipv4Addr::new(255, 255, 0, 0));
        assert!(without_address[0].same_interface(&configured[0]));
    }
}
