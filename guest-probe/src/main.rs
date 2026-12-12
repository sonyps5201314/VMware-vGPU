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

#[path = "../../guest-wire/draw.rs"]
mod draw;
#[path = "../../guest-wire/frames.rs"]
mod frames;
#[path = "../../guest-wire/packet.rs"]
mod packet;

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
        write(b"RGFX03\n");
        if read(&mut token, 2500) && token[0] != 0 {
            break;
        }
    }
    if token[0] == 0 {
        return false;
    }
    const _: () = assert!(frames::COUNT <= draw::STREAM_LIMIT);
    write(&frames::COUNT.to_le_bytes());
    for seq in 1..=4u64 + u64::from(frames::COUNT) {
        let value = token[0].wrapping_add(seq as u8 * 29);
        let sample = if seq > 4 {
            let index = (seq - 5) as u32;
            let rect = frames::bounds(index);
            let [left, top, width, height] = rect;
            if draw::payload_len(rect).is_none() {
                return false;
            }
            write(&frames::header(rect));
            for y in top..top + height {
                for x in left..left + width {
                    write(&frames::reference(token[0], index, x, y));
                }
            }
            let (bytes, n) = draw::texture(seq, rect);
            write(&bytes[..n]);
            frames::sample(token[0], index).to_le_bytes()
        } else if seq == 1 {
            write(&packet::fill(seq, value));
            [value; 8]
        } else {
            write(draw::palette(value).as_flattened());
            write(&draw::encode(seq, value));
            draw::expected(value).to_le_bytes()
        };
        let mut r = [0u8; 80];
        if !read(&mut r, 80000) {
            return false;
        }
        if !packet::verify(seq, sample, &r) {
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
