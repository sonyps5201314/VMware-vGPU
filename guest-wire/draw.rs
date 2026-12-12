// 只用 core，UEFI 与 Darwin 客体共用相同的小端 Reims 命令布局。
const CONTEXT: u64 = 2 << 40;
pub const BYTES: usize = 896;
pub const SIDE: u64 = 128;
pub const QUEUE: u64 = CONTEXT + 1;
pub const OUTPUT: u64 = CONTEXT + 2;
pub const UNIFORMS: u64 = CONTEXT + 5;
pub const TARGET: u64 = CONTEXT + 6;
pub const PIPELINE: u64 = CONTEXT + 8;

pub fn split(value: u8) -> (u64, u64) {
    (
        24 + u64::from(value) % 81,
        24 + u64::from(value.rotate_left(3)) % 81,
    )
}

pub fn palette(value: u8) -> [[u8; 4]; 4] {
    [
        [value, 47, 229, 255],
        [196, value, 33, 255],
        [55, 199, value, 255],
        [255 - value, 32, 111, 255],
    ]
}

struct Writer {
    bytes: [u8; BYTES],
    at: usize,
}

impl Writer {
    fn word(&mut self, n: u64) {
        self.bytes[self.at..self.at + 8].copy_from_slice(&n.to_le_bytes());
        self.at += 8;
    }
    fn op(&mut self, tag: u16, words: &[u64]) {
        let len = 8 + words.len() * 8;
        self.word(u64::from(tag) | ((len as u64) << 32));
        for &n in words {
            self.word(n);
        }
    }
}

pub fn encode(seq: u64, value: u8) -> [u8; BYTES] {
    let mut msg = Writer {
        bytes: [0; BYTES],
        at: 0,
    };
    msg.word(0x300 | ((BYTES as u64) << 32));
    msg.word(seq);
    msg.word(QUEUE);
    msg.word(200 + seq);
    msg.word((BYTES - 40) as u64);

    // 一个颜色附件，开始时清空，结束时保留渲染目标。
    let mut pass = [0; 30];
    pass[0] = 1;
    pass[19] = TARGET;
    pass[25] = 2 | (1 << 32);
    msg.op(1, &pass);
    msg.op(0x1000, &[PIPELINE]);
    msg.op(0x1001, &[UNIFORMS, 0, 0]);
    let (sx, sy) = split(value);
    let areas = [
        [0, 0, sx, sy],
        [sx, 0, SIDE - sx, sy],
        [0, sy, sx, SIDE - sy],
        [sx, sy, SIDE - sx, SIDE - sy],
    ];
    for (index, rect) in areas.iter().enumerate() {
        msg.op(0x1002, &[UNIFORMS, (index as u64 + 1) * 256, 0]);
        msg.op(0x1005, rect);
        msg.op(0x1006, &[3, 0, 3]);
    }
    msg.op(4, &[]);
    msg.op(3, &[]);
    msg.op(
        0x3003,
        &[
            TARGET,
            OUTPUT,
            0,
            0,
            0,
            0,
            0,
            SIDE,
            SIDE,
            1,
            0,
            SIDE * 4,
            SIDE * SIDE * 4,
        ],
    );
    msg.op(4, &[]);
    msg.op(8, &[]);
    assert_eq!(msg.at, BYTES);
    msg.bytes
}

pub fn digest(bytes: impl IntoIterator<Item = u8>) -> u64 {
    bytes.into_iter().fold(0xcbf29ce484222325u64, |h, b| {
        (h ^ u64::from(b)).wrapping_mul(0x100000001b3)
    })
}

pub fn expected(value: u8) -> u64 {
    let colors = palette(value);
    let (sx, sy) = split(value);
    digest((0..SIDE * SIDE).flat_map(|i| {
        let index = usize::from(i % SIDE >= sx) + 2 * usize::from(i / SIDE >= sy);
        let [r, g, b, a] = colors[index];
        [b, g, r, a]
    }))
}
