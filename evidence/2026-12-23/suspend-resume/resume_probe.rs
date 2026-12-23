//! 挂起/恢复探针：映射当前 vmx 的客体 RAM（视图 A），等 vmx 退出（挂起），等新的 vmx 起来后映射它的
//! （视图 B），看 A 与 B 是否互相可见（同一文件的同一份页），还是恢复时读进了别的内存。
//! 标记写在信箱页（BAR0，预留）0xF00 起的三个 u64，那里两边都不用；写前核实全零，完后清零。

#[path = "../../../../host/reims-vmware-host/src/guest_ram.rs"]
#[allow(dead_code)]
mod guest_ram;

use std::path::Path;
use std::time::{Duration, Instant};

use windows_sys::Win32::System::ProcessStatus::K32GetMappedFileNameW;
use windows_sys::Win32::System::Threading::{GetCurrentProcess, INFINITE, WaitForSingleObject};

const VMX: &str = r"F:\Virtual Machines\VMware-vGPU-Tahoe26\macos.vmx";
const BAR0_PHYS: u64 = 0x1_FFE0_0000;
const MARK_AT: usize = 0xF00;
const PAGE: u64 = 4096;

fn other(s: impl Into<String>) -> std::io::Error {
    std::io::Error::other(s.into())
}

fn vm_state(vmx: &Path) -> String {
    std::fs::read_to_string(vmx)
        .ok()
        .and_then(|t| {
            t.lines()
                .filter_map(|l| l.split_once('='))
                .find(|(k, _)| k.trim().eq_ignore_ascii_case("checkpoint.vmState"))
                .map(|(_, v)| v.trim().trim_matches('"').to_string())
        })
        .unwrap_or_default()
}

fn mapped_name(view: *mut u8) -> String {
    let mut buf = [0u16; 1024];
    // SAFETY: 缓冲区长度如实给出。
    let n = unsafe { K32GetMappedFileNameW(GetCurrentProcess(), view.cast(), buf.as_mut_ptr(), buf.len() as u32) };
    if n == 0 {
        return format!("（无文件：{}）", std::io::Error::last_os_error());
    }
    String::from_utf16_lossy(&buf[..n as usize])
}

/// vmware.log 中新 vmx 的内存文件行（打开的分页文件、打不开的报错）。
fn paging_lines(pid: u32) -> Vec<String> {
    let log = Path::new(VMX).with_file_name("vmware.log");
    let tag = format!("vmware-vmx.exe {pid} ");
    std::fs::read(&log)
        .map(|b| String::from_utf8_lossy(&b).into_owned())
        .unwrap_or_default()
        .lines()
        .filter(|l| l.contains(&tag) && (l.contains("paging file") || l.contains("Prefetch")))
        .map(|l| l.split_once("] ").map_or(l, |(_, r)| r).to_string())
        .collect()
}

fn compare(a: *mut u8, b: *mut u8, memsize: u64) -> (u64, u64, Option<u64>) {
    let mut diff = 0u64;
    let mut total = 0u64;
    let mut first = None;
    for (p, l, off) in guest_ram::ram_ranges(memsize) {
        for i in 0..l / PAGE {
            let o = (off + i * PAGE) as usize;
            // SAFETY: 两个视图都覆盖整个 section；并发改动只让比较结果不准，不越界。
            let (pa, pb) = unsafe {
                (std::slice::from_raw_parts(a.add(o), PAGE as usize), std::slice::from_raw_parts(b.add(o), PAGE as usize))
            };
            total += 1;
            if pa != pb {
                diff += 1;
                first.get_or_insert(p + i * PAGE);
            }
        }
    }
    (diff, total, first)
}

fn run() -> std::io::Result<()> {
    let vmx = Path::new(VMX);
    let memsize = guest_ram::memsize(vmx)?;
    let (pid, process) = guest_ram::vmx_process(vmx)?;
    let section = guest_ram::guest_ram_section(pid, &process, memsize)?;
    let a = guest_ram::map_whole(&section, memsize)?;
    let bar0 = guest_ram::section_offset(memsize, BAR0_PHYS, PAGE).ok_or_else(|| other("BAR0 不在 RAM 中"))?;
    // SAFETY: BAR0 页在视图内，标记在页内。
    let mark_a = unsafe { a.add(bar0 as usize + MARK_AT) }.cast::<u64>();
    // 上一轮的标记（"RESUME0n"）可能经恢复的懒加载留在这里：清掉。
    let ours = |v: u64| v == 0 || (v & !0xff00_0000_0000_0000) == 0x0030_454d_5553_4552;
    if (0..3).all(|i| ours(unsafe { mark_a.add(i).read_volatile() })) {
        unsafe { std::ptr::write_bytes(mark_a, 0, 3) };
    }
    let zero = (0..3).all(|i| unsafe { mark_a.add(i).read_volatile() } == 0);
    println!("A：vmx {pid}，客体 RAM {} GiB，信箱页标记区{}", memsize >> 30, if zero { "全零" } else { "非零" });
    println!("A 的文件：{}", mapped_name(a));
    if !zero {
        return Err(other("标记区非零，不写"));
    }
    println!("等 vmx {pid} 退出（挂起）……");
    // SAFETY: 进程句柄带 SYNCHRONIZE。
    unsafe { WaitForSingleObject(process.0, INFINITE) };
    let gone = Instant::now();
    println!("vmx {pid} 已退出；checkpoint.vmState = {:?}", vm_state(vmx));
    println!("A 的文件此时：{}", mapped_name(a));
    // SAFETY: 视图在进程结束前一直映射。
    unsafe { mark_a.write_volatile(0x3130_454d_5553_4552) }; // "RESUME01"
    println!("挂起期间经 A 写下标记 1");
    let (pid2, process2) = loop {
        match guest_ram::vmx_process(vmx) {
            Ok((p, h)) if p != pid => break (p, h),
            _ => std::thread::sleep(Duration::from_millis(100)),
        }
    };
    println!("新 vmx {pid2}（退出后 {:.1} s）；checkpoint.vmState = {:?}", gone.elapsed().as_secs_f64(), vm_state(vmx));
    let born = Instant::now();
    // 不碰新 vmx（不复制它的句柄），直到它的日志写出打开了哪个分页文件、预取完毕。
    loop {
        let lines = paging_lines(pid2);
        if lines.iter().any(|l| l.contains("Prefetch")) || born.elapsed() > Duration::from_secs(90) {
            for l in &lines {
                println!("  vmware.log：{l}");
            }
            break;
        }
        std::thread::sleep(Duration::from_millis(200));
    }
    std::thread::sleep(Duration::from_secs(3));
    let section2 = loop {
        match guest_ram::guest_ram_section(pid2, &process2, memsize) {
            Ok(s) => break s,
            Err(e) if born.elapsed() > Duration::from_secs(120) => return Err(e),
            Err(_) => std::thread::sleep(Duration::from_millis(50)),
        }
    };
    let b = guest_ram::map_whole(&section2, memsize)?;
    println!("新 section 已映射为 B（新 vmx 起来后 {:.2} s）", born.elapsed().as_secs_f64());
    println!("B 的文件：{}", mapped_name(b));
    println!("A 的文件此时：{}", mapped_name(a));
    // SAFETY: 同上。
    let mark_b = unsafe { b.add(bar0 as usize + MARK_AT) }.cast::<u64>();
    unsafe {
        println!("B 读标记 1：{:#018x}", mark_b.read_volatile());
        mark_a.add(1).write_volatile(0x3230_454d_5553_4552);
        println!("经 A 写标记 2，B 随即读到：{:#018x}", mark_b.add(1).read_volatile());
        mark_b.add(2).write_volatile(0x3330_454d_5553_4552);
        println!("经 B 写标记 3，A 随即读到：{:#018x}", mark_a.add(2).read_volatile());
    }
    for round in 0..4 {
        let t = Instant::now();
        let (diff, total, first) = compare(a, b, memsize);
        println!(
            "第 {round} 轮（B 映射后 {:.1} s，比较用 {:.2} s）：{total} 页中 A/B 不同 {diff} 页，首个 {first:#x?}",
            born.elapsed().as_secs_f64(),
            t.elapsed().as_secs_f64()
        );
        std::thread::sleep(Duration::from_secs(4));
    }
    // SAFETY: 标记区三个 u64 都在视图内。
    unsafe { std::ptr::write_bytes(mark_a, 0, 3) };
    println!("标记区已清零");
    Ok(())
}

fn main() {
    if let Err(e) = run() {
        eprintln!("失败：{e}");
        std::process::exit(1);
    }
}
