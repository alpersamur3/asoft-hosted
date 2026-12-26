//! Read-only, bounded sampling for a screen-off A/B. Never locks, wakes, or changes the phone.

use crate::adb::Adb;
use anyhow::{bail, ensure, Context, Result};
use std::io::{self, Read, Write};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const INTERVAL: Duration = Duration::from_secs(5);
const DEADLINE: Duration = Duration::from_secs(8);
const HEADER: &str = "label\tutc_epoch_s\tguest\tcase_dC\tbattery_dC\tcurrent_uA_raw\tvoltage_uV\tcharge_uAh\tusb_online\tstatus\tcpu_total_ticks\tcpu_idle_ticks\tsuspend_success";

// Static command: no arguments from the host are interpolated. Avoid single quotes, since Adb::root_cmd
// wraps this string for su. Read named files only; don't walk sysfs or inspect other processes.
const READ_SAMPLE: &str = r#"
read_one() { cat "$1" 2>/dev/null || printf NA; }
b=/sys/class/power_supply/battery
p=$(read_one /data/local/tmp/oneios/session/xnuhost.pid)
guest=0
case "$p" in ""|*[!0-9]*) ;; *)
    if grep -a -q xnuhost "/proc/$p/cmdline" 2>/dev/null; then guest=1; fi ;;
esac
printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n" "$guest" "$(read_one "$b/lrp")" "$(read_one "$b/temp")" "$(read_one "$b/current_now")" "$(read_one "$b/voltage_now")" "$(read_one "$b/charge_counter")" "$(read_one /sys/class/power_supply/usb/online)" "$(read_one "$b/status")" "$(read_one /sys/power/suspend_stats/success)"
head -n 1 /proc/stat
"#;

pub fn parse_label(value: &str) -> Result<String, String> {
    if value.is_empty() || !value.bytes().all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_')) {
        return Err("label must contain only ASCII letters, digits, hyphens or underscores".into());
    }
    Ok(value.to_owned())
}

#[derive(Debug)]
struct Sample<'a> {
    fields: [&'a str; 9],
    total: u64,
    idle: u64,
}

fn parse_sample(output: &str) -> Result<Sample<'_>> {
    let mut lines = output.lines();
    let fields: [&str; 9] = lines
        .next()
        .unwrap_or_default()
        .split('\t')
        .collect::<Vec<_>>()
        .try_into()
        .map_err(|_| anyhow::anyhow!("incomplete standby metric row"))?;
    ensure!(matches!(fields[0], "0" | "1"), "invalid guest marker");
    let mut cpu = lines.next().unwrap_or_default().split_whitespace();
    ensure!(cpu.next() == Some("cpu"), "missing aggregate CPU counters");
    let ticks: Vec<u64> = cpu.take(8).map(str::parse).collect::<Result<_, _>>()?;
    ensure!(ticks.len() == 8, "incomplete aggregate CPU counters");
    let total = ticks.iter().try_fold(0u64, |sum, value| sum.checked_add(*value)).context("CPU counter overflow")?;
    // Guest counters already appear in user/nice. Only idle + iowait belong in the idle share.
    let idle = ticks[3].checked_add(ticks[4]).context("CPU idle counter overflow")?;
    Ok(Sample { fields, total, idle })
}

impl Sample<'_> {
    fn check_case(&self) -> Result<()> {
        let case = self.fields[1].parse::<u32>().ok();
        ensure!(
            self.fields[1].bytes().all(|b| b.is_ascii_digit()) && case.is_some_and(|t| (150..=400).contains(&t)),
            "Stopped sampling: case sensor missing, outside its expected range, or above 40°C."
        );
        Ok(())
    }

    fn write(&self, mut out: impl Write, label: &str, utc: u64) -> Result<()> {
        writeln!(
            out,
            "{label}\t{utc}\t{}\t{}\t{}\t{}",
            self.fields[..8].join("\t"),
            self.total,
            self.idle,
            self.fields[8],
        )?;
        out.flush()?;
        Ok(())
    }
}

fn read_sample(adb: &Adb) -> Result<String> {
    let mut child = adb.exec_out(&adb.root_cmd(READ_SAMPLE))?;
    let until = Instant::now() + DEADLINE;
    let status = loop {
        match child.try_wait() {
            Ok(Some(status)) => break status,
            Ok(None) if Instant::now() < until => thread::sleep(Duration::from_millis(20)),
            result => {
                let _ = child.kill();
                let _ = child.wait();
                result?;
                bail!("standby sample timed out after {} seconds", DEADLINE.as_secs());
            }
        }
    };
    ensure!(status.success(), "standby sampling failed on the phone ({status})");
    let mut output = String::new();
    child.stdout.take().context("ADB sample output pipe missing")?.read_to_string(&mut output)?;
    Ok(output)
}

pub fn run(adb: &Adb, label: &str, count: u32) -> Result<()> {
    adb.need_root()?;
    let mut out = io::stdout().lock();
    writeln!(out, "{HEADER}")?;
    out.flush()?;
    let mut initial_guest = None;
    for i in 0..count {
        let utc = SystemTime::now().duration_since(UNIX_EPOCH).context("host clock is before the Unix epoch")?;
        let output = read_sample(adb)?;
        let row = parse_sample(&output)?;
        row.write(&mut out, label, utc.as_secs())?;
        row.check_case()?;
        let guest = row.fields[0] == "1";
        ensure!(initial_guest.is_none_or(|initial| initial == guest), "Stopped sampling: the OneiOS session changed.");
        initial_guest = Some(guest);
        if i + 1 < count {
            // Five seconds of quiet between ADB reads, even when one read is slow.
            thread::sleep(INTERVAL);
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const SAMPLE: &str = "1\t361\t325\t-142323\t4032423\t1000420\t0\tDischarging\t14\ncpu  1 2 3 4 5 6 7 8 500 600\r\n";

    #[test]
    fn outputs_raw_discharge_and_only_primary_cpu_ticks() {
        let row = parse_sample(SAMPLE).unwrap();
        row.check_case().unwrap();
        let mut out = Vec::new();
        row.write(&mut out, "ios-locked", 100).unwrap();
        assert_eq!(
            String::from_utf8(out).unwrap(),
            "ios-locked\t100\t1\t361\t325\t-142323\t4032423\t1000420\t0\tDischarging\t36\t9\t14\n"
        );
    }

    #[test]
    fn missing_and_hot_case_fail_closed() {
        for case in ["NA", "149", "401", "+360", ""] {
            assert!(parse_sample(&SAMPLE.replace("361", case)).unwrap().check_case().is_err());
        }
        for case in ["150", "400"] {
            parse_sample(&SAMPLE.replace("361", case)).unwrap().check_case().unwrap();
        }
    }

    #[test]
    fn rejects_malformed_output_or_labels() {
        assert!(parse_sample("1\t361\t325").is_err());
        assert!(parse_sample(&SAMPLE.replace("cpu ", "cpu1 ")).is_err());
        assert!(parse_label("oneui-locked_1").is_ok());
        for label in ["", "a\tb", "data/s", "a b", "a'"] {
            assert!(parse_label(label).is_err());
        }
    }
}
