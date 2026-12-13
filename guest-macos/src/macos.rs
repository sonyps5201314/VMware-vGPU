//! Finder 入口。原生 Metal 和远端 Reims 的检查结果分别呈现。
use super::{run, texture};
use libloading::Library;
use std::{
    ffi::{CStr, CString, c_char, c_void},
    fs,
    net::SocketAddrV4,
    path::PathBuf,
    ptr,
};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
type Id = *mut c_void;
type Msg = unsafe extern "C" fn(Id, Id) -> Id;
type Notify = unsafe extern "C" fn(f64, usize, Id, Id, Id, Id, Id, Id, Id, Id, *mut usize) -> i32;
#[repr(C)]
struct Range {
    start: usize,
    length: usize,
}

fn notify(message: &str) -> Result<()> {
    // 框架所用字符串在同步提示框返回后才释放。
    unsafe {
        let lib =
            Library::new("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")?;
        let create = lib.get::<unsafe extern "C" fn(Id, *const c_char, u32) -> Id>(
            b"CFStringCreateWithCString",
        )?;
        let display = lib.get::<Notify>(b"CFUserNotificationDisplayAlert")?;
        let release = lib.get::<unsafe extern "C" fn(Id)>(b"CFRelease")?;
        let null = ptr::null_mut();
        let msg = CString::new(message)?;
        let title = create(null, c"VMware vGPU".as_ptr(), 0x08000100);
        let body = create(null, msg.as_ptr(), 0x08000100);
        let mut answer = 0;
        let result = display(
            0.0,
            1,
            null,
            null,
            null,
            title,
            body,
            null,
            null,
            null,
            &mut answer,
        );
        if !title.is_null() {
            release(title);
        }
        if !body.is_null() {
            release(body);
        }
        if result != 0 {
            return Err(format!("无法显示结果，返回码 {result}").into());
        }
    }
    Ok(())
}

fn metal() -> Result<String> {
    // 只对当前应用加载系统框架。调用签名针对 x86-64 macOS，NSRange 为两个 NSUInteger。
    unsafe {
        let objc = Library::new("/usr/lib/libobjc.A.dylib")?;
        let metal = Library::new("/System/Library/Frameworks/Metal.framework/Metal")?;
        let register =
            objc.get::<unsafe extern "C" fn(*const c_char) -> Id>(b"sel_registerName")?;
        let sel = |name: &CStr| register(name.as_ptr());
        let create = metal.get::<unsafe extern "C" fn() -> Id>(b"MTLCreateSystemDefaultDevice")?;
        let send = objc.get::<Msg>(b"objc_msgSend")?;
        let no_ret = objc.get::<unsafe extern "C" fn(Id, Id)>(b"objc_msgSend")?;
        let status = objc.get::<unsafe extern "C" fn(Id, Id) -> usize>(b"objc_msgSend")?;
        let buffer =
            objc.get::<unsafe extern "C" fn(Id, Id, usize, usize) -> Id>(b"objc_msgSend")?;
        let fill = objc.get::<unsafe extern "C" fn(Id, Id, Id, Range, u8)>(b"objc_msgSend")?;
        let utf8 = objc.get::<unsafe extern "C" fn(Id, Id) -> *const c_char>(b"objc_msgSend")?;
        let push = objc.get::<unsafe extern "C" fn() -> Id>(b"objc_autoreleasePoolPush")?;
        let pop = objc.get::<unsafe extern "C" fn(Id)>(b"objc_autoreleasePoolPop")?;
        let pool = push();
        let device = create();
        if device.is_null() {
            pop(pool);
            return Ok("未发现系统默认 Metal 设备".into());
        }
        let name = utf8(send(device, sel(c"name")), sel(c"UTF8String"));
        let label = if name.is_null() {
            "未知设备".to_owned()
        } else {
            CStr::from_ptr(name).to_string_lossy().into_owned()
        };
        let queue = send(device, sel(c"newCommandQueue"));
        let memory = buffer(device, sel(c"newBufferWithLength:options:"), 4096, 0);
        let command = send(queue, sel(c"commandBuffer"));
        let encoder = send(command, sel(c"blitCommandEncoder"));
        let outcome = (|| -> Result<()> {
            if [queue, memory, command, encoder]
                .iter()
                .any(|p| p.is_null())
            {
                return Err("原生命令队列、共享缓冲或编码器不可用".into());
            }
            let data = send(memory, sel(c"contents")).cast::<u8>();
            if data.is_null() {
                return Err("原生共享缓冲不可读".into());
            }
            data.write_bytes(0, 4096);
            fill(
                encoder,
                sel(c"fillBuffer:range:value:"),
                memory,
                Range {
                    start: 0,
                    length: 4096,
                },
                0x5a,
            );
            no_ret(encoder, sel(c"endEncoding"));
            no_ret(command, sel(c"commit"));
            no_ret(command, sel(c"waitUntilCompleted"));
            let state = status(command, sel(c"status"));
            if state != 4 {
                return Err(format!("命令未完成，状态 {state}").into());
            }
            if std::slice::from_raw_parts(data, 4096)
                .iter()
                .any(|v| *v != 0x5a)
            {
                return Err("原生 GPU 读回不一致".into());
            }
            Ok(())
        })();
        for obj in [memory, queue, device] {
            if !obj.is_null() {
                no_ret(obj, sel(c"release"));
            }
        }
        pop(pool);
        Ok(match outcome {
            Ok(()) => format!("{label}，原生填充 4096 字节匹配"),
            Err(e) => format!("{label}，原生验证失败，{e}"),
        })
    }
}

fn endpoint() -> Result<(SocketAddrV4, bool)> {
    let path = std::env::current_exe()?
        .parent()
        .ok_or("缺少 MacOS 路径")?
        .parent()
        .ok_or("缺少 Contents 路径")?
        .join("Resources/endpoint.txt");
    let preview = path.with_file_name("return.txt").is_file();
    Ok((fs::read_to_string(path)?.trim().parse()?, preview))
}

pub fn launch() -> Result<()> {
    let system = std::process::Command::new("/usr/bin/sw_vers").output()?;
    let version = String::from_utf8_lossy(&system.stdout);
    let local = metal().unwrap_or_else(|e| format!("检查失败，{e}"));
    let mut gallery = Vec::new();
    let remote = endpoint().and_then(|(addr, preview)| {
        let mut capture = |_: u64, pixels: &[u8]| {
            gallery.push(pixels.to_vec());
            Ok(())
        };
        run(
            addr,
            texture::Stream::open(None)?,
            if preview { Some(&mut capture) } else { None },
        )?;
        Ok(addr)
    });
    let result = match &remote {
        Ok(addr) => format!("RGFXPASS，{addr}，7 次提交均通过"),
        Err(e) => format!("连接或验证失败，{e}"),
    };
    let report = format!(
        "{}\n系统 Metal　{local}\n\n外部 Reims　{result}",
        version.trim_end()
    );
    if let Some(home) = std::env::var_os("HOME") {
        let file = PathBuf::from(home).join("Library/Logs/VMware-vGPU-Probe.log");
        let _ = fs::write(file, &report);
    }
    if remote.is_ok() && !gallery.is_empty() {
        let bmp = super::surface::sheet(&gallery)?;
        if let Err(e) = show_frames(&report, &bmp) {
            notify(&format!("{report}\n预览失败，{e}"))?;
        }
    } else {
        notify(&report)?;
    }
    remote.map(|_| ())
}

fn show_frames(report: &str, bmp: &[u8]) -> Result<()> {
    let body = CString::new(report)?;
    // 仅在 Finder 启动的主线程显示。AppKit 复制 BMP 字节，弹窗关闭后再释放图像和视图。
    unsafe {
        let _appkit = Library::new("/System/Library/Frameworks/AppKit.framework/AppKit")?;
        let objc = Library::new("/usr/lib/libobjc.A.dylib")?;
        let class = objc.get::<unsafe extern "C" fn(*const c_char) -> Id>(b"objc_getClass")?;
        let register =
            objc.get::<unsafe extern "C" fn(*const c_char) -> Id>(b"sel_registerName")?;
        let sel = |s: &CStr| register(s.as_ptr());
        let msg = objc.get::<Msg>(b"objc_msgSend")?;
        let object = objc.get::<unsafe extern "C" fn(Id, Id, Id) -> Id>(b"objc_msgSend")?;
        let set = objc.get::<unsafe extern "C" fn(Id, Id, Id)>(b"objc_msgSend")?;
        let release = objc.get::<unsafe extern "C" fn(Id, Id)>(b"objc_msgSend")?;
        let string =
            objc.get::<unsafe extern "C" fn(Id, Id, *const c_char) -> Id>(b"objc_msgSend")?;
        let bytes =
            objc.get::<unsafe extern "C" fn(Id, Id, *const u8, usize) -> Id>(b"objc_msgSend")?;
        let run = objc.get::<unsafe extern "C" fn(Id, Id) -> isize>(b"objc_msgSend")?;
        let push = objc.get::<unsafe extern "C" fn() -> Id>(b"objc_autoreleasePoolPush")?;
        let pop = objc.get::<unsafe extern "C" fn(Id)>(b"objc_autoreleasePoolPop")?;
        let pool = push();
        let ns = |s: &CStr| {
            string(
                class(c"NSString".as_ptr()),
                sel(c"stringWithUTF8String:"),
                s.as_ptr(),
            )
        };
        let app = msg(class(c"NSApplication".as_ptr()), sel(c"sharedApplication"));
        let data = bytes(
            class(c"NSData".as_ptr()),
            sel(c"dataWithBytes:length:"),
            bmp.as_ptr(),
            bmp.len(),
        );
        let img = object(
            msg(class(c"NSImage".as_ptr()), sel(c"alloc")),
            sel(c"initWithData:"),
            data,
        );
        let view = object(
            class(c"NSImageView".as_ptr()),
            sel(c"imageViewWithImage:"),
            img,
        );
        let alert = msg(class(c"NSAlert".as_ptr()), sel(c"new"));
        let ok = ![app, data, img, view, alert].iter().any(|o| o.is_null());
        if ok {
            release(view, sel(c"sizeToFit"));
            set(
                alert,
                sel(c"setMessageText:"),
                ns(c"宿主 GPU 回传的六帧画面"),
            );
            set(alert, sel(c"setInformativeText:"), ns(&body));
            set(alert, sel(c"setAccessoryView:"), view);
            object(alert, sel(c"addButtonWithTitle:"), ns(c"关闭"));
            run(alert, sel(c"runModal"));
        }
        release(alert, sel(c"release"));
        release(img, sel(c"release"));
        pop(pool);
        if !ok {
            return Err("无法建立 AppKit 图像视图".into());
        }
    }
    Ok(())
}
