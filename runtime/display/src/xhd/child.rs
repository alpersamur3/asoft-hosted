// SPDX-License-Identifier: MIT
//! The child surface that display-present=ahb posts its write-only buffers on (xhd::present, jni.rs's Ahb).
//!
//! First ASurfaceControl_createFromWindow on the layer's window, as YumikoHayamato/OneiOS cdb297bbf did. It needs the
//! window to name its SurfaceControl, and on an SM-S938B with Android 17 (S938BXXUDDZJB, 2026-11-29/30) the layer's
//! BLASTBufferQueue surface gave none: every session fell back to the window path (`no child surface of the layer
//! (ASurfaceControl_createFromWindow gave none)`). Then ASurfaceControl_create under the layer's own SurfaceControl,
//! taken from Java with ASurfaceControl_fromJava (API 34): the same parent, without asking the window for it.

/// Which call made the child.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Route {
    /// ASurfaceControl_createFromWindow on the layer's window.
    Window,
    /// ASurfaceControl_create under the layer's SurfaceControl (ASurfaceControl_fromJava).
    Parent,
}

impl Route {
    pub fn as_str(self) -> &'static str {
        match self {
            Route::Window => "ASurfaceControl_createFromWindow on the layer's window",
            Route::Parent => "ASurfaceControl_create under the layer's SurfaceControl (createFromWindow gave none)",
        }
    }
}

/// The child: `from_window` first; when it gives none and `parent` is not null, `from_parent(parent)`. Err: why
/// neither gave one (the caller logs it and takes the window path).
pub fn open<C, P>(
    from_window: impl FnOnce() -> *mut C,
    parent: *mut P,
    from_parent: impl FnOnce(*mut P) -> *mut C,
) -> Result<(*mut C, Route), String> {
    let child = from_window();
    if !child.is_null() {
        return Ok((child, Route::Window));
    }
    if parent.is_null() {
        return Err("ASurfaceControl_createFromWindow gave none, and the layer's SurfaceControl was not to be had \
                    (ASurfaceControl_fromJava: API 34)"
            .into());
    }
    let child = from_parent(parent);
    if child.is_null() {
        return Err("ASurfaceControl_createFromWindow gave none, and so did ASurfaceControl_create under the layer's \
                    SurfaceControl"
            .into());
    }
    Ok((child, Route::Parent))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ptr(n: usize) -> *mut u8 {
        n as *mut u8
    }

    #[test]
    fn the_window_first() {
        let mut asked = false;
        let got = open(
            || ptr(8),
            ptr(16),
            |_| {
                asked = true;
                ptr(24)
            },
        );
        assert_eq!(got, Ok((ptr(8), Route::Window)));
        assert!(!asked, "the parent is not asked when the window gives a child");
    }

    #[test]
    fn the_parent_when_the_window_gives_none() {
        let got = open(std::ptr::null_mut, ptr(16), |p: *mut u8| {
            assert_eq!(p, ptr(16));
            ptr(24)
        });
        assert_eq!(got, Ok((ptr(24), Route::Parent)));
    }

    #[test]
    fn none_without_a_parent() {
        let got = open(std::ptr::null_mut::<u8>, std::ptr::null_mut::<u8>(), |_| ptr(24));
        assert!(got.unwrap_err().contains("ASurfaceControl_fromJava"));
    }

    #[test]
    fn none_when_both_give_none() {
        let got = open(std::ptr::null_mut::<u8>, ptr(16), |_| std::ptr::null_mut());
        assert!(got.unwrap_err().contains("so did ASurfaceControl_create"));
    }
}
