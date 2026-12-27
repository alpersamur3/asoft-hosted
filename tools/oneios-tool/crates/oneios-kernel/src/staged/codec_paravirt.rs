// Written with `oneios-tool kernel gen codec` (2026-11-15): no Python original.
/// DroidVMVTParavirt.cpp's lines that change.
///
/// 8. The service's sandbox grant (2026-12-04, `fix-120fps-latency`): the phone's boot of 2026-12-04 refused Safari
///    its video codec. Playing in Safari, the kernel answered WebKit's one VideoToolbox paravirtualization open with
///    `IOUC AppleVideoToolboxParavirtualizationUserClient failed MACF in process pid 810, com.apple.WebKit` (pid 810
///    is `com.apple.WebKit.GPU`, the process that decodes WebKit's video, oneios-top's same boot): with the grant
///    unset, `native_sandbox_grant` returns false (kernel/patches/oneios-hosted/0033-gpu-grant-decides.patch), the
///    open fell to the sandbox's verdict, and the WebKit GPU process's profile (24A446's, which names the codec user
///    clients of a real iPhone, not a paravirtualization guest's) refuses the class, while `videocodecd`'s and
///    `cameracaptured`'s pass it (the same boot decoded avc1 through videocodecd, 144 frames). Safari then decoded
///    everything in software: `com.apple.WebKit.Web[808] cpu 120%, com.apple.WebKit.GPU[810] 102%`, and software
///    H.264 heated the phone. The grant lists the processes that legitimately run VideoToolbox sessions against this
///    service (`com.apple.WebKit*`: the prefix form zzw-native-sandbox-grant-patterns.patch matches, however the
///    32-character name holds, the GPU process's, the networking's and WebContent's; `videocodecd`: the codec daemon,
///    whose sessions proved the device), so the hosted IOUserClient.cpp takes the grant for their verdicts (0033:
///    both the service open's and the user client's), as it does for the GPU's. Every other process keeps the
///    sandbox's verdict. The name is `NativeSandboxGrantProcess` on the service, as the display's (`backboardd`),
///    the Wi-Fi interface's (`wifid,wifip2pd`) and the Droid-VM GPU carry.
pub const CODEC_PARAVIRT: &[(&str, &str)] = &[(
    "        setProperty(\"IOUserClientClass\", \"AppleVideoToolboxParavirtualizationUserClient\");\n",
    r#"        setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
        // OneiOS (kernel gen codec, edit 8): the sandbox grant (kernel/patches/oneios-hosted/0033-gpu-grant-decides.patch
        // reads NativeSandboxGrantProcess in place of the sandbox's verdict). Without it the WebKit GPU process's profile
        // refused this class (the 2026-12-04 boot's `IOUC AppleVideoToolboxParavirtualizationUserClient failed MACF in
        // process pid 810, com.apple.WebKit`), Safari decoded every video in software and the phone heated.
        setProperty("NativeSandboxGrantProcess", "com.apple.WebKit*,videocodecd");
"#,
)];

#[cfg(test)]
mod tests {
    use super::CODEC_PARAVIRT;

    /// The anchor is the line upstream's start() sets the user client class with (DroidVMVTParavirt.cpp, the only
    /// setProperty there): the replacement must keep it, add the grant, and both must name the strings the hosted
    /// kernel and the grant matcher read.
    #[test]
    fn grant_edit_shape() {
        let (anchor, replacement) = CODEC_PARAVIRT[0];
        assert_eq!(CODEC_PARAVIRT.len(), 1);
        assert!(replacement.contains(anchor), "the replacement keeps the anchored line");
        assert!(replacement.contains("NativeSandboxGrantProcess"), "the property the 0033 grant reads");
        assert!(replacement.contains("\"com.apple.WebKit*,videocodecd\""), "the granted callers");
        assert!(
            anchor.matches("setProperty").count() == 1 && anchor.ends_with('\n'),
            "the anchor is upstream's one setProperty line, newline ended"
        );
    }
}
