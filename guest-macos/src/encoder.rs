use super::{draw, packet};

unsafe extern "C" {
    fn vgpu_encode(
        seq: u64,
        value: u8,
        x: u16,
        y: u16,
        width: u16,
        height: u16,
        out: *mut u8,
        capacity: u32,
    ) -> u32;
}

fn message(seq: u64, value: u8, rect: [u16; 4]) -> std::io::Result<Vec<u8>> {
    let [x, y, w, h] = rect;
    let mut bytes = vec![0; draw::BYTES];
    // C++ 接口只在调用期间使用该输出区，异常在接口内转成长度 0。
    let len = unsafe {
        vgpu_encode(
            seq,
            value,
            x,
            y,
            w,
            h,
            bytes.as_mut_ptr(),
            bytes.len() as u32,
        )
    } as usize;
    if len == 0 || len > bytes.len() {
        return Err(std::io::Error::other("Reims 编码失败"));
    }
    bytes.truncate(len);
    Ok(bytes)
}

pub fn fill(seq: u64, value: u8) -> std::io::Result<Vec<u8>> {
    let msg = message(seq, value, [0; 4])?;
    debug_assert_eq!(msg.as_slice(), &packet::fill(seq, value));
    Ok(msg)
}
pub fn paint(seq: u64, value: u8) -> std::io::Result<Vec<u8>> {
    let (x, y) = draw::split(value);
    let msg = message(seq, value, [x as u16, y as u16, 0, 0])?;
    debug_assert_eq!(msg.as_slice(), &draw::encode(seq, value));
    Ok(msg)
}
pub fn texture(seq: u64, rect: [u16; 4]) -> std::io::Result<Vec<u8>> {
    let msg = message(seq, 0, rect)?;
    let (expected, len) = draw::texture(seq, rect);
    debug_assert_eq!(msg.as_slice(), &expected[..len]);
    Ok(msg)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn original_encoder_matches_guest() {
        for value in 0..=255u8 {
            assert_eq!(fill(1, value).unwrap(), packet::fill(1, value));
            assert_eq!(paint(2, value).unwrap(), draw::encode(2, value));
        }
        for seq in 5..=1028 {
            let x = (seq % 128) as u16;
            let y = (seq / 8 % 128) as u16;
            for rect in [[x, y, 128 - x, 128 - y], [0; 4]] {
                let (raw, n) = draw::texture(seq, rect);
                assert_eq!(texture(seq, rect).unwrap(), raw[..n]);
            }
        }
    }

    #[test]
    fn invalid_commands_are_rejected() {
        assert!(message(0, 0, [0; 4]).is_err());
        assert!(message(1029, 0, draw::FULL).is_err());
        assert!(message(2, 0, [0; 4]).is_err());
        assert!(message(5, 0, [127, 0, 2, 1]).is_err());
        assert!(message(5, 0, [1, 1, 0, 1]).is_err());
    }
}
