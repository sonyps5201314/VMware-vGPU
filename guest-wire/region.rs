use super::draw;

pub fn dirty(old: &[u8], new: &[u8]) -> [u16; 4] {
    assert_eq!(new.len(), draw::IMAGE_BYTES);
    if old.is_empty() {
        return draw::FULL;
    }
    assert_eq!(old.len(), draw::IMAGE_BYTES);
    let side = draw::SIDE as usize;
    let (mut left, mut top, mut right, mut bottom) = (side, side, 0, 0);
    for (i, (a, b)) in old
        .as_chunks::<4>()
        .0
        .iter()
        .zip(new.as_chunks::<4>().0)
        .enumerate()
    {
        if a != b {
            let (x, y) = (i % side, i / side);
            left = left.min(x);
            top = top.min(y);
            right = right.max(x + 1);
            bottom = bottom.max(y + 1);
        }
    }
    if right == 0 {
        [0; 4]
    } else {
        [
            left as u16,
            top as u16,
            (right - left) as u16,
            (bottom - top) as u16,
        ]
    }
}

pub fn append(image: &[u8], rect: [u16; 4], out: &mut Vec<u8>) {
    let [x, y, w, h] = rect.map(usize::from);
    for n in rect {
        out.extend(n.to_le_bytes());
    }
    for row in y..y + h {
        let base = (row * draw::SIDE as usize + x) * 4;
        out.extend_from_slice(&image[base..base + w * 4]);
    }
}
