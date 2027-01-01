// SPDX-License-Identifier: LGPL-3.0-or-later
//! asoft-gpu-host: the GPU process of the hosted iOS 27 (route A of MALI-IOS27-DESIGN.md), phase M0.
//! `--floor-report` is the M0 deliverable; `--serve` is a skeleton (serve.rs says what is stubbed).

mod cli;
mod crash;
mod floor_report;
mod floor_tables;
mod rvg;
mod serve;
mod summary;
mod sysinfo;
mod wire;

use cli::Command;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let code = match cli::parse(&args) {
        Err(e) => {
            eprintln!("asoft-gpu-host: {e}\n{}", cli::USAGE);
            64
        }
        Ok(Command::Help) => {
            print!("{}", cli::USAGE);
            0
        }
        Ok(Command::Version) => {
            println!("asoft-gpu-host {} (wire {}, floor of {})", env!("CARGO_PKG_VERSION"), wire::WIRE_VERSION, floor_report::FLOOR_SOURCE);
            0
        }
        Ok(Command::FloorReport { no_open }) => {
            let out = std::io::stdout();
            let mut lock = out.lock();
            floor_report::run(&mut lock, &floor_report::Options { no_open })
        }
        Ok(Command::ProbeSmall { no_open }) => {
            let out = std::io::stdout();
            let mut lock = out.lock();
            floor_report::probe_small(&mut lock, no_open)
        }
        Ok(Command::Serve(opts)) => {
            crash::install();
            serve::run(opts)
        }
    };
    use std::io::Write;
    let _ = std::io::stdout().flush();
    std::process::exit(code);
}
