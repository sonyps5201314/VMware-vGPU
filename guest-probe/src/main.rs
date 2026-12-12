#![no_main]
#![no_std]

use core::{arch::asm, time::Duration};
use uefi::{
    Status, boot, entry, println,
    runtime::{self, ResetType},
};

const COM1: u16 = 0x3f8;
fn put(reg: u16, v: u8) {
    // 仅在本实验虚拟机的 UEFI 应用内访问虚拟 COM1。
    unsafe {
        asm!("out dx, al",in("dx") COM1+reg,in("al") v,options(nomem,nostack,preserves_flags))
    }
}
fn get(reg: u16) -> u8 {
    let v: u8;
    unsafe {
        asm!("in al, dx",in("dx") COM1+reg,out("al") v,options(nomem,nostack,preserves_flags))
    }
    v
}
fn write(bytes: &[u8]) {
    for &byte in bytes {
        for _ in 0..10000 {
            if get(5) & 0x20 != 0 {
                break;
            }
            core::hint::spin_loop();
        }
        put(0, byte);
    }
}

fn read(data: &mut [u8], mut ticks: u32) -> bool {
    for byte in data {
        while get(5) & 1 == 0 {
            if ticks == 0 {
                return false;
            }
            ticks -= 1;
            boot::stall(Duration::from_micros(100));
        }
        *byte = get(0);
    }
    true
}

fn fill(seq: u64, value: u8) -> [u8; 104] {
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

fn test() -> bool {
    put(1, 0);
    put(3, 0x80);
    put(0, 1);
    put(1, 0);
    put(3, 3);
    put(2, 7);
    put(4, 0xb);
    let mut token = [0u8; 1];
    for _ in 0..120 {
        write(b"RGFX01\n");
        if read(&mut token, 2500) && token[0] != 0 {
            break;
        }
    }
    if token[0] == 0 {
        return false;
    }
    for seq in 1..=4u64 {
        let value = token[0].wrapping_add(seq as u8 * 29);
        write(&fill(seq, value));
        let mut r = [0u8; 80];
        if !read(&mut r, 80000) {
            return false;
        }
        for (at, tag, size) in [(0, 0x406u32, 24u32), (24, 0x400, 48)] {
            if r[at..at + 4] != tag.to_le_bytes()
                || r[at + 4..at + 8] != size.to_le_bytes()
                || r[at + 8..at + 16] != seq.to_le_bytes()
                || r[at + 16..at + 24] != (200 + seq).to_le_bytes()
            {
                return false;
            }
        }
        if r[64..72] != [0; 8] || r[72..] != [value; 8] {
            return false;
        }
        println!("Reims sequence {} complete, value {}", seq, value);
        write(&[0xac, seq as u8, value]);
    }
    true
}

#[entry]
fn main() -> Status {
    let _ = uefi::helpers::init();
    println!("VMware vGPU RGFX serial validation");
    let ok = test();
    if ok {
        write(b"RGFXPASS\n");
    } else {
        write(b"RGFXFAIL\n");
    }
    println!("Result: {}", ok);
    boot::stall(Duration::from_millis(750));
    runtime::reset(
        ResetType::SHUTDOWN,
        if ok {
            Status::SUCCESS
        } else {
            Status::DEVICE_ERROR
        },
        None,
    );
    Status::DEVICE_ERROR
}
