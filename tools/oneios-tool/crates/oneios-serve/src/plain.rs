//! User-facing plain-English title + guidance attached to `oneios-serve` `refused` and `failed` events
//! (`plain_title`, `plain_line`), moving tool-error translation out of OneOS's Kotlin `OneiosPlain.kt`.

pub fn for_error(cmd: &str, code: &str, text: &str) -> Option<(&'static str, &'static str)> {
    let t = text.to_lowercase();
    let msg = match (cmd, code) {
        (_, "space") => (
            "Not enough space",
            "Free space on internal storage, then try again. What was downloaded stays for the next run.",
        ),
        (_, "heat") => (
            "Phone is too warm",
            "Let the phone cool down, then try again. What was downloaded stays for the next run.",
        ),
        (_, "battery") => (
            "Battery is too low",
            "Charge the phone above 15%, then try again. What was downloaded stays for the next run.",
        ),
        (_, "session") => ("An iOS session is still open", "Return to One UI first, then try again."),
        (_, "network") => (
            "Download couldn't finish",
            "Check your network connection and try again — the download resumes from where it stopped.",
        ),
        (_, "changed") => {
            ("Apple's file changed", "The server's file changed while downloading. Start the download again.")
        }
        (_, "auth") => (
            "Couldn't decrypt Apple's file",
            "Check your network connection (Apple's key service is needed) and try again.",
        ),
        (_, "mismatch") => {
            ("Apple's files didn't check out", "A file didn't match the profile's hash; nothing was kept. Try again.")
        }
        (_, "audit") => (
            "The new kernel didn't pass its checks",
            "Nothing was changed; the kernel in use stays. Open the report for details.",
        ),
        (_, "not-ported") => {
            ("This runtime can't finish this step yet", "Get the latest OneiOS runtime, then try again.")
        }
        (_, "unknown") => ("This runtime's tool is too old", "Get the latest OneiOS runtime, then try again."),
        (_, "usage") | (_, "outside") => (
            "OneOS and the runtime don't agree",
            "Update OneOS and the OneiOS runtime so both are current, then try again.",
        ),
        ("make-image", "not-found") if t.contains("kernel's inputs") || t.contains("lib/kb") => {
            ("Pairing files are missing", "Get the latest OneiOS runtime, then tap Make iOS image again.")
        }
        (_, "not-found") => (
            "A file is missing",
            "A required file is not on the phone. Check the runtime and image files, then try again.",
        ),
        ("prelink", _) => (
            "The kernel couldn't be built",
            "Nothing was changed; the kernel in use stays. Open the report for details.",
        ),
        ("im4p", _) => {
            ("Apple's kernelcache couldn't be decoded", "Nothing was kept. Tap Update the kernel to download it again.")
        }
        ("fetch", _) => ("Couldn't download from Apple", "Check your connection and try again."),
        _ => return None,
    };
    Some(msg)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn maps_common_serve_errors_to_plain_messages() {
        assert_eq!(for_error("make-image", "space", "37 GB needed").unwrap().0, "Not enough space");
        assert_eq!(for_error("prelink", "audit", "2 binds failed").unwrap().0, "The new kernel didn't pass its checks");
        assert_eq!(for_error("fetch", "network", "timeout").unwrap().0, "Download couldn't finish");
        assert!(for_error("ping", "weird", "x").is_none());
    }
}
