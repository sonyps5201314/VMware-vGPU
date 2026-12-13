use super::draw::{FULL, SIDE};
pub const COUNT: u32 = 3;
pub const PATCH: [u16; 4] = [39, 51, 37, 23];

pub fn reference(seed: u8, frame: u32, x: u16, y: u16) -> [u8; 4] {
    let x = x as u8;
    let y = y as u8;
    if frame > 0 && (39..76).contains(&x) && (51..74).contains(&y) {
        let border = x == 39 || x == 75 || y == 51 || y == 73;
        return if border {
            [255; 4]
        } else {
            [20, seed, 248, 255]
        };
    }
    let offset = (x as i32 - 64).pow(2) + (y as i32 - 64).pow(2);
    let edge = (offset / 128) % 2 == 0;
    [if edge { 222 } else { 60 }, y * 2, x * 2, 255]
}

pub fn sample(seed: u8, frame: u32) -> u64 {
    super::draw::digest(
        (0..SIDE * SIDE).flat_map(|i| reference(seed, frame, (i % SIDE) as u16, (i / SIDE) as u16)),
    )
}

pub fn bounds(frame: u32) -> [u16; 4] {
    match frame {
        0 => FULL,
        1 => PATCH,
        _ => [0; 4],
    }
}

#[cfg(target_os = "uefi")]
pub fn header(rect: [u16; 4]) -> [u8; 8] {
    let mut bytes = [0; 8];
    for (chunk, n) in bytes.as_chunks_mut::<2>().0.iter_mut().zip(rect) {
        chunk.copy_from_slice(&n.to_le_bytes())
    }
    bytes
}
