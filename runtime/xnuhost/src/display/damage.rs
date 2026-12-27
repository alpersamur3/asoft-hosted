// SPDX-License-Identifier: MIT
//! Damage for the DRM copy path: what of the panel's next buffer is older than the frame.
//!
//! The guest's blob flush names a rectangle, but SurfaceFlinger flushes the whole scanout for a moving clock, so the
//! rectangle is only a hint. The copy thread hashes the guest's frame in tiles from one copy to the next and copies
//! what actually changed (`DamageTrack` in display.rs); the KMS buffer chain keeps, per buffer, the union of the
//! damage since that buffer was last written (`DamageSet`, here), because with four rotating buffers a frame must
//! also copy what its buffer missed while the others were on the panel.
//!
//! This module is pure (no syscalls, no guest memory) so its tests run anywhere: `rustc --test damage.rs`.

/// A rectangle (x, y, w, h); w or h 0: none.
pub(crate) type Rect = (u32, u32, u32, u32);

/// The most rectangles a buffer's damage is kept as before they are folded into one box. The copy path pays a
/// fan-out (a 4-strip pool for a large rectangle) per rectangle, so a handful is worth keeping; a frame that changes
/// in more places than this is better copied as one rectangle than as a dozen small ones.
pub(crate) const MAX_DAMAGE_RECTS: usize = 8;

pub(crate) fn rect_empty(r: Rect) -> bool {
    r.2 == 0 || r.3 == 0
}

/// The smallest rectangle holding both.
pub(crate) fn rect_union(a: Rect, b: Rect) -> Rect {
    if rect_empty(a) {
        return b;
    }
    if rect_empty(b) {
        return a;
    }
    let (x, y) = (a.0.min(b.0), a.1.min(b.1));
    let (x2, y2) = ((a.0 + a.2).max(b.0 + b.2), (a.1 + a.3).max(b.1 + b.3));
    (x, y, x2 - x, y2 - y)
}

/// Whether two non-empty rectangles overlap or touch along an edge (a diagonal corner too: their union box then
/// covers only those pixels and the copies are rows anyway).
fn rect_touch(a: Rect, b: Rect) -> bool {
    a.0 <= b.0.saturating_add(b.2)
        && b.0 <= a.0.saturating_add(a.2)
        && a.1 <= b.1.saturating_add(b.3)
        && b.1 <= a.1.saturating_add(a.3)
}

/// The damage of one buffer: the rectangles that must be copied into it, at most [`MAX_DAMAGE_RECTS`] of them
/// (then one box). Empty: nothing to copy.
#[derive(Clone, Copy, Debug)]
pub(crate) struct DamageSet {
    rects: [Rect; MAX_DAMAGE_RECTS],
    n: usize,
}

impl DamageSet {
    pub(crate) const EMPTY: DamageSet = DamageSet { rects: [(0, 0, 0, 0); MAX_DAMAGE_RECTS], n: 0 };

    /// The whole frame, as a rectangle.
    pub(crate) fn full(w: u32, h: u32) -> DamageSet {
        DamageSet::from_rect((0, 0, w, h))
    }

    pub(crate) fn from_rect(r: Rect) -> DamageSet {
        let mut d = DamageSet::EMPTY;
        d.add(r);
        d
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.n == 0
    }

    pub(crate) fn rects(&self) -> &[Rect] {
        &self.rects[..self.n]
    }

    /// The smallest rectangle holding all of it; (0, 0, 0, 0) when empty.
    pub(crate) fn bbox(&self) -> Rect {
        let mut b = (0, 0, 0, 0);
        for &r in self.rects() {
            b = rect_union(b, r);
        }
        b
    }

    /// Adds a rectangle, merging it into any rectangle it overlaps or touches (so two adjacent tiles become the strip
    /// they lie on). Past [`MAX_DAMAGE_RECTS`] they are kept as the one box that holds them.
    pub(crate) fn add(&mut self, r: Rect) {
        if rect_empty(r) {
            return;
        }
        let mut r = r;
        // The union with one rectangle can touch another: merge until it touches none.
        loop {
            let mut merged = None;
            for (i, &existing) in self.rects[..self.n].iter().enumerate() {
                if rect_touch(existing, r) {
                    merged = Some(i);
                    break;
                }
            }
            match merged {
                Some(i) => {
                    r = rect_union(self.rects[i], r);
                    self.remove(i);
                }
                None => break,
            }
        }
        if self.n < MAX_DAMAGE_RECTS {
            self.rects[self.n] = r;
            self.n += 1;
        } else {
            let mut boxed = r;
            for &existing in self.rects() {
                boxed = rect_union(boxed, existing);
            }
            self.n = 0;
            self.add(boxed);
        }
    }

    pub(crate) fn add_all(&mut self, rects: &[Rect]) {
        for &r in rects {
            self.add(r);
        }
    }

    fn remove(&mut self, i: usize) {
        debug_assert!(i < self.n);
        self.rects[i..self.n].rotate_left(1);
        self.n -= 1;
        self.rects[self.n] = (0, 0, 0, 0);
    }
}

impl Default for DamageSet {
    fn default() -> Self {
        DamageSet::EMPTY
    }
}

/// The tests compare a taken set with the rectangle it is expected to cover (one rectangle in every existing case).
impl PartialEq<Rect> for DamageSet {
    fn eq(&self, other: &Rect) -> bool {
        self.bbox() == *other
    }
}

/// The tiles of `tiles_x` x `tiles_y` that differ between two frames' hashes, as rectangles of `tile` pixels
/// (clipped to `w` x `h`). Adjacent changed tiles merge into one rectangle (a row of tiles of a changed strip is one
/// copy); more than [`MAX_DAMAGE_RECTS`] separate regions become one box.
pub(crate) fn changed_tiles(
    old: &[u64],
    new: &[u64],
    tiles_x: u32,
    tiles_y: u32,
    tile: u32,
    w: u32,
    h: u32,
) -> DamageSet {
    let mut d = DamageSet::EMPTY;
    for ty in 0..tiles_y {
        for tx in 0..tiles_x {
            let i = (ty * tiles_x + tx) as usize;
            if i >= old.len() || i >= new.len() || old[i] == new[i] {
                continue;
            }
            let x = tx.saturating_mul(tile);
            let y = ty.saturating_mul(tile);
            d.add((x, y, tile.min(w.saturating_sub(x)), tile.min(h.saturating_sub(y))));
        }
    }
    d
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn union_and_empty() {
        assert_eq!(rect_union((0, 0, 0, 0), (1, 2, 3, 4)), (1, 2, 3, 4));
        assert_eq!(rect_union((0, 10, 5, 5), (2, 0, 5, 5)), (0, 0, 7, 15));
        assert!(rect_empty((5, 5, 0, 9)));
    }

    #[test]
    fn adjacent_rects_merge_into_one() {
        let mut d = DamageSet::EMPTY;
        d.add((0, 0, 64, 64));
        d.add((64, 0, 64, 64));
        d.add((128, 0, 32, 64));
        assert_eq!(d.rects(), &[(0, 0, 160, 64)]);
        // and a tile under that strip makes one taller rectangle
        d.add((0, 64, 160, 64));
        assert_eq!(d.rects(), &[(0, 0, 160, 128)]);
    }

    #[test]
    fn separate_regions_stay_separate_until_eight() {
        let mut d = DamageSet::EMPTY;
        for i in 0..MAX_DAMAGE_RECTS {
            d.add((i as u32 * 100, 0, 10, 10));
        }
        assert_eq!(d.rects().len(), MAX_DAMAGE_RECTS);
        d.add((900, 900, 10, 10));
        assert_eq!(d.rects(), &[(0, 0, 910, 910)]); // the ninth becomes the box of them all
    }

    #[test]
    fn changed_tiles_marks_and_merges() {
        // 4 x 3 tiles of 64: a changed row of two tiles, and one far tile
        let (tx, ty) = (4, 3);
        let old = vec![7u64; (tx * ty) as usize];
        let mut new = old.clone();
        let row = |ty: usize| ty * tx as usize;
        new[row(1)] = 8; // (0, 64)
        new[row(1) + 1] = 8; // (64, 64)
        new[row(2) + 3] = 8; // (192, 128)
        let d = changed_tiles(&old, &new, tx, ty, 64, 256, 192);
        assert_eq!(d.rects(), &[(0, 64, 128, 64), (192, 128, 64, 64)]);
    }

    #[test]
    fn changed_tiles_clips_the_right_and_bottom_edge() {
        let (tx, ty) = (3, 2);
        let old = vec![1u64; 6];
        let mut new = old.clone();
        new[5] = 2; // last tile: 128..192 x 64..100 (the bottom row is 36 px, the rightmost tile is not clipped)
        let d = changed_tiles(&old, &new, tx, ty, 64, 200, 100);
        assert_eq!(d.bbox(), (128, 64, 64, 36));
    }

    #[test]
    fn no_change_is_empty() {
        let old = vec![3u64; 12];
        assert!(changed_tiles(&old, &old, 4, 3, 64, 256, 192).is_empty());
    }
}
