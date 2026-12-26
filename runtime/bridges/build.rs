use std::{env, path::PathBuf, process::Command};

fn main() {
    let vendor = std::path::Path::new("baseband/vendor");
    println!("cargo:rerun-if-changed={}", vendor.display());
    if std::env::var("CARGO_CFG_TARGET_OS").is_ok_and(|os| os == "android" || os == "linux") {
        let mut c = cc::Build::new();
        if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
            let ndk_cc = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap()).join("../ndk-cc");
            println!("cargo:rerun-if-changed={}", ndk_cc.display());
            for name in ["NDK", "ANDROID_NDK_ROOT", "ANDROID_NDK_HOME", "HOME"] {
                println!("cargo:rerun-if-env-changed={name}");
            }
            let output = Command::new(&ndk_cc).arg("--oneios-print-ar").output().expect("run OneiOS NDK wrapper");
            assert!(output.status.success(), "OneiOS NDK wrapper could not locate llvm-ar");
            let ar = String::from_utf8(output.stdout).expect("UTF-8 NDK archiver path");
            c.compiler(ndk_cc).archiver(ar.trim_end());
        }
        c.std("gnu11").warnings(true);
        for file in [
            "qmi/qmi_core.c",
            "qmi/qmi_msgs.c",
            "qmi/qmi_sim.c",
            "qmi/euicc_read.c",
            "qmi/qmux_proxy.c",
            "qmi/voice_state.c",
            "baseband/sim.c",
            "baseband/celldata.c",
            "shim.c",
        ] {
            c.file(vendor.join(file));
        }
        c.compile("oneios_qmux");
    }
}
