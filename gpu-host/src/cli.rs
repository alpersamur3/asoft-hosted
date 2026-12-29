// SPDX-License-Identifier: LGPL-3.0-or-later
//! The command line.

#[derive(Debug, PartialEq, Eq)]
pub enum Command {
    Help,
    Version,
    FloorReport { no_open: bool },
    /// Internal: the small floor's answers, run by `--floor-report` itself with M2V_SMALL_FLOOR set.
    ProbeSmall { no_open: bool },
    Serve(ServeOpts),
}

#[derive(Debug, PartialEq, Eq)]
pub struct ServeOpts {
    pub wire_fd: i32,
    pub mem_fd: i32,
    pub lib: Option<String>,
    pub ram_base: Option<u64>,
    pub ram_size: Option<u64>,
    /// Offset in the memory fd of the region (the library's BAR 2 memory), if the region lives there.
    pub region_off: Option<u64>,
    /// Guest physical address of the region: only logged (the guest maps the region itself).
    pub region_pa: Option<u64>,
    /// The region's size the engine carved: must be the library's (1 GiB), else READY refuses.
    pub region_size: Option<u64>,
    pub no_device: bool,
}

pub const USAGE: &str = "usage:
  asoft-gpu-host --floor-report [--no-open]
      Open the system Vulkan, list its physical devices and say, item by item, whether each meets the
      floor of the GPU route (metal2vulkan's runtime), and the same for its small floor (M2V_SMALL_FLOOR);
      it also reads the CPU (LSE atomics, PAC), kernel, device nodes and a few properties. It ends with
      the verdict lines and a block of `asoft: key: value` lines a script can read. It only reads.
      Exit code 0 the full floor passes, 3 only the small floor passes, 1 refused by both, 2 no Vulkan
      loader / instance / device, 64 bad command line. --no-open: do not try Device::new.
  asoft-gpu-host --serve <wire-fd> <mem-fd> [--lib PATH] [--ram-base PA] [--ram-size N]
                 [--region-off OFF] [--region-pa PA] [--region-size N] [--no-device]
      The GPU process of the hosted iOS 27: <wire-fd> is a connected SOCK_SEQPACKET socket, <mem-fd> the
      guest RAM memfd. --ram-base: guest physical address of its first byte; --ram-size: the bytes of
      RAM (from offset 0). --region-off: byte offset in <mem-fd> where the device's region lives (it is
      mapped from there, shared with the guest); --region-pa: its guest physical address (logged);
      --region-size: its size, which must be 1 GiB (the library's). --lib: libreims_vgpu.so (default:
      the one beside this executable, found through /proc/self/exe; LD_LIBRARY_PATH is not used).
  asoft-gpu-host --version
";

fn parse_u64(s: &str) -> Result<u64, String> {
    let t = s.trim();
    let r = if let Some(h) = t.strip_prefix("0x").or_else(|| t.strip_prefix("0X")) { u64::from_str_radix(h, 16) } else { t.parse::<u64>() };
    r.map_err(|_| format!("not a number: {s}"))
}

fn parse_fd(s: &str) -> Result<i32, String> {
    s.parse::<i32>().ok().filter(|n| *n >= 0).ok_or_else(|| format!("not a descriptor number: {s}"))
}

pub fn parse(args: &[String]) -> Result<Command, String> {
    let mut it = args.iter().map(String::as_str);
    match it.next() {
        None | Some("--help") | Some("-h") => Ok(Command::Help),
        Some("--version") | Some("-V") => Ok(Command::Version),
        Some("--floor-report") => {
            let mut no_open = false;
            for a in it {
                match a {
                    "--no-open" => no_open = true,
                    other => return Err(format!("--floor-report: unknown argument {other}")),
                }
            }
            Ok(Command::FloorReport { no_open })
        }
        Some("--probe-small") => {
            let mut no_open = false;
            for a in it {
                match a {
                    "--no-open" => no_open = true,
                    other => return Err(format!("--probe-small: unknown argument {other}")),
                }
            }
            Ok(Command::ProbeSmall { no_open })
        }
        Some("--serve") => {
            let wire_fd = parse_fd(it.next().ok_or("--serve needs <wire-fd> <mem-fd>")?)?;
            let mem_fd = parse_fd(it.next().ok_or("--serve needs <wire-fd> <mem-fd>")?)?;
            let (mut lib, mut ram_base, mut ram_size, mut no_device) = (None, None, None, false);
            let (mut region_off, mut region_pa, mut region_size) = (None, None, None);
            while let Some(a) = it.next() {
                match a {
                    "--lib" => lib = Some(it.next().ok_or("--lib needs a path")?.to_string()),
                    "--ram-base" => ram_base = Some(parse_u64(it.next().ok_or("--ram-base needs a value")?)?),
                    "--ram-size" => ram_size = Some(parse_u64(it.next().ok_or("--ram-size needs a value")?)?),
                    "--region-off" => region_off = Some(parse_u64(it.next().ok_or("--region-off needs a value")?)?),
                    "--region-pa" => region_pa = Some(parse_u64(it.next().ok_or("--region-pa needs a value")?)?),
                    "--region-size" => region_size = Some(parse_u64(it.next().ok_or("--region-size needs a value")?)?),
                    "--no-device" => no_device = true,
                    other => return Err(format!("--serve: unknown argument {other}")),
                }
            }
            if wire_fd == mem_fd {
                return Err("--serve: the wire and the memory descriptor are the same number".into());
            }
            Ok(Command::Serve(ServeOpts { wire_fd, mem_fd, lib, ram_base, ram_size, region_off, region_pa, region_size, no_device }))
        }
        Some(other) => Err(format!("unknown argument {other}")),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p(a: &[&str]) -> Result<Command, String> {
        parse(&a.iter().map(|s| s.to_string()).collect::<Vec<_>>())
    }

    #[test]
    fn modes_parse() {
        assert_eq!(p(&[]), Ok(Command::Help));
        assert_eq!(p(&["--version"]), Ok(Command::Version));
        assert_eq!(p(&["--floor-report"]), Ok(Command::FloorReport { no_open: false }));
        assert_eq!(p(&["--floor-report", "--no-open"]), Ok(Command::FloorReport { no_open: true }));
        assert_eq!(p(&["--probe-small"]), Ok(Command::ProbeSmall { no_open: false }));
        let base = ServeOpts { wire_fd: 3, mem_fd: 4, lib: None, ram_base: None, ram_size: None, region_off: None, region_pa: None, region_size: None, no_device: false };
        assert_eq!(p(&["--serve", "3", "4"]), Ok(Command::Serve(base)));
        assert_eq!(
            p(&["--serve", "3", "4", "--lib", "/a/b.so", "--ram-base", "0x800000000", "--ram-size", "4096", "--region-off", "0x40000000", "--region-pa", "0x900000000", "--region-size", "0x40000000", "--no-device"]),
            Ok(Command::Serve(ServeOpts {
                wire_fd: 3, mem_fd: 4, lib: Some("/a/b.so".into()), ram_base: Some(0x8_0000_0000), ram_size: Some(4096),
                region_off: Some(0x4000_0000), region_pa: Some(0x9_0000_0000), region_size: Some(0x4000_0000), no_device: true,
            }))
        );
    }

    #[test]
    fn bad_lines_are_refused() {
        assert!(p(&["--serve", "3"]).is_err());
        assert!(p(&["--serve", "x", "4"]).is_err());
        assert!(p(&["--serve", "-1", "4"]).is_err());
        assert!(p(&["--serve", "3", "3"]).is_err());
        assert!(p(&["--serve", "3", "4", "--ram-base"]).is_err());
        assert!(p(&["--serve", "3", "4", "--ram-base", "zz"]).is_err());
        assert!(p(&["--serve", "3", "4", "--region-off"]).is_err());
        assert!(p(&["--floor-report", "--bogus"]).is_err());
        assert!(p(&["--nonsense"]).is_err());
        assert!(p(&["--probe-small", "--bogus"]).is_err());
    }
}
