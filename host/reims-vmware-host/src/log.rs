//! 统一输出：独立进程写 stdout（照旧），进程内（DLL 注入 vmx，无控制台）改写到日志文件。
//!
//! 共用模块里一律用 [`say!`] 而非 println!：独立进程默认落到 stdout；inproc 在服务起步时调
//! [`to_file`] 把 sink 换成日志文件，之后所有 say! 都追加写文件并立即 flush（崩溃也不丢行）。

use std::fs::OpenOptions;
use std::io::Write;
use std::path::Path;
use std::sync::{Mutex, OnceLock};

/// 进程内模式的日志文件；未设置（独立进程）时 say! 走 stdout。
static SINK: OnceLock<Mutex<std::fs::File>> = OnceLock::new();

/// 把输出改写到 `path`（追加）。只在进程内服务起步时调一次；设过之后再调无效。
pub fn to_file(path: &Path) -> std::io::Result<()> {
    let file = OpenOptions::new().create(true).append(true).open(path)?;
    let _ = SINK.set(Mutex::new(file));
    Ok(())
}

/// 已改写到文件即 true（供需要区分两种落法的地方判断，如避免再碰 stdout）。
pub fn to_file_set() -> bool {
    SINK.get().is_some()
}

/// say! 的落点：有文件 sink 写文件，否则 stdout。
pub fn line(args: std::fmt::Arguments) {
    match SINK.get() {
        Some(sink) => {
            if let Ok(mut file) = sink.lock() {
                let _ = writeln!(file, "{args}");
                let _ = file.flush();
            }
        }
        None => println!("{args}"),
    }
}

/// 像 println! 一样用，但遵从当前 sink（stdout 或日志文件）。
#[macro_export]
macro_rules! say {
    ($($arg:tt)*) => { $crate::log::line(format_args!($($arg)*)) };
}
