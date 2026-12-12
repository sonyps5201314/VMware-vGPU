pub fn fill(seq: u64, value: u8) -> [u8; 104] {
    let mut buf = [0u8; 104];
    buf[0..4].copy_from_slice(&0x300u32.to_le_bytes());
    buf[4..8].copy_from_slice(&104u32.to_le_bytes());
    buf[8..16].copy_from_slice(&seq.to_le_bytes());
    let queue = (2u64 << 40) + 1;
    buf[16..24].copy_from_slice(&queue.to_le_bytes());
    buf[24..32].copy_from_slice(&(200 + seq).to_le_bytes());
    buf[32..40].copy_from_slice(&64u64.to_le_bytes());
    for (at, tag, len) in [(40, 3u16, 8u32), (48, 0x3009, 40), (88, 4, 8), (96, 8, 8)] {
        buf[at..at + 2].copy_from_slice(&tag.to_le_bytes());
        buf[at + 4..at + 8].copy_from_slice(&len.to_le_bytes());
    }
    buf[56..64].copy_from_slice(&(queue + 1).to_le_bytes());
    buf[72..80].copy_from_slice(&65536u64.to_le_bytes());
    buf[80] = value;
    buf
}
pub fn verify(seq: u64, sample: [u8; 8], r: &[u8; 80]) -> bool {
    for (at, tag, size) in [(0, 0x406u32, 24u32), (24, 0x400, 48)] {
        if r[at..at + 4] != tag.to_le_bytes()
            || r[at + 4..at + 8] != size.to_le_bytes()
            || r[at + 8..at + 16] != seq.to_le_bytes()
            || r[at + 16..at + 24] != (200 + seq).to_le_bytes()
        {
            return false;
        }
    }
    let start = u64::from_le_bytes(r[48..56].try_into().unwrap());
    let end = u64::from_le_bytes(r[56..64].try_into().unwrap());
    end >= start && r[64..72] == [0; 8] && r[72..] == sample
}
