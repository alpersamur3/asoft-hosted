//! The staged engine's zero time stamp (staged/audio.rs): the publisher as staged, taken out of the made-up golden
//! source's result, compiled for the host and run over 60 s of periods. Skipped where there is no `c++`.

use oneios_kernel::build_oneios_audio;
use std::path::Path;
use std::process::Command;

const HARNESS: &str = r#"
#include <cstdint>
#include <cstdio>
#include <initializer_list>
struct EngineStatus { volatile uint64_t sampleTime, hostTime; };
static EngineStatus engine_status;
static EngineStatus *status() { return &engine_status; }
enum { Rate = 48000, RingFrames = 8192, PeriodFrames = 240 };
static uint64_t absolute(uint64_t frames) { return frames * 24000000ULL / Rate; }   // the 24 MHz counter
static volatile uint64_t oneios_audio_stamps;

int main() {
    const uint64_t startTime = 123456789, total = 60ULL * Rate;
    const bool isActuator = false;
    engine_status.sampleTime = 0;
    engine_status.hostTime = startTime;
    uint64_t done = 0;
//PUBLISHER
    uint64_t last = 0, stamps = 0;
    while (done < total) {
        done += PeriodFrames;
        oneios_zero_stamp();
        const uint64_t now = engine_status.sampleTime;
        if (now != last) {
            if (now - last != RingFrames) { printf("stamp %llu after %llu\n", (unsigned long long)now, (unsigned long long)last); return 1; }
            if (now > done || done - now >= PeriodFrames) { printf("stamp %llu published at frame %llu\n", (unsigned long long)now, (unsigned long long)done); return 1; }
            last = now;
            stamps++;
        }
        if (engine_status.hostTime != startTime + absolute(last)) { printf("host time of stamp %llu\n", (unsigned long long)last); return 1; }
    }
    if (stamps != total / RingFrames || oneios_audio_stamps != stamps) { printf("%llu stamps\n", (unsigned long long)stamps); return 1; }

    // Upstream's rule, the same check: it must fail it.
    uint64_t old_last = 0, broken = 0;
    for (uint64_t d = PeriodFrames; d <= total; d += PeriodFrames)
        if (d % RingFrames == 0) { if (d - old_last != RingFrames) broken++; old_last = d; }
    if (!broken) { printf("upstream's rule passes\n"); return 1; }
    printf("%llu stamps, one ring apart; upstream's rule: first stamp at frame %u, %llu broken steps\n", (unsigned long long)stamps,
           122880u, (unsigned long long)broken);
    return 0;
}
"#;

#[test]
fn the_zero_time_stamp_moves_one_ring_at_a_time() {
    if Command::new("c++").arg("--version").output().is_err() {
        eprintln!("no c++ here: the zero time stamp was not run");
        return;
    }
    let golden = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/kernelgen/golden/synthetic/audio.in");
    let staged = build_oneios_audio::staged_text(std::fs::read_to_string(&golden).unwrap()).unwrap();
    // The golden file too (tests/golden.rs checks every edit list, but does not compile while another list's test is out of date).
    assert_eq!(staged, std::fs::read_to_string(golden.with_extension("out")).unwrap());
    assert!(staged.contains("{ done += PeriodFrames; oneios_zero_stamp(); continue; }"), "the skipped period publishes too");
    assert_eq!(staged.matches("oneios_zero_stamp();").count(), 2);
    let from = staged.find("    auto oneios_zero_stamp = [&]() {\n").expect("the publisher");
    let body = &staged[from..from + staged[from..].find("\n    };\n").expect("its end") + 8];
    let body = body.replace("\"dmb ish\"", "\"\""); // the store order's barrier: Arm's instruction
    let dir = std::env::temp_dir().join(format!("oneios-audio-stamp-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let (source, program) = (dir.join("stamp.cpp"), dir.join("stamp"));
    std::fs::write(&source, HARNESS.replace("//PUBLISHER\n", &body)).unwrap();
    let built = Command::new("c++").args(["-std=c++17", "-O2", "-o"]).arg(&program).arg(&source).status().unwrap();
    assert!(built.success(), "the staged publisher does not compile: {}", source.display());
    let run = Command::new(&program).output().unwrap();
    let said = String::from_utf8_lossy(&run.stdout);
    println!("{}", said.trim());
    assert!(run.status.success(), "{said}");
    std::fs::remove_dir_all(&dir).unwrap();
}
