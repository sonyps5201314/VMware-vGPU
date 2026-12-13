//! 从已验证的本地 Apple 文件组装能交给 OC4VM 引导的 GPT 镜像。
#[path = "../../reims-util/src/image/mod.rs"]
#[allow(dead_code)]
mod image;

mod http {
    pub fn part_path(path: &std::path::Path) -> std::path::PathBuf {
        let mut name = path.as_os_str().to_owned();
        name.push(".part");
        name.into()
    }
}
use anyhow::{Context, Result, ensure};
use image::{Data, Fs, Volume};
use sha2::{Digest, Sha256};
use std::{
    fs::{self, File, OpenOptions},
    io::{Read, Seek, SeekFrom, Write},
    path::{Path, PathBuf},
};

const PACKAGE: &str = "InstallAssistant.pkg";
const RECOVERY: &str = "BaseSystem.dmg";
const PACKAGE_LEN: u64 = 18388869343;
const DMG_LEN: u64 = 960530321;
const DMG_HASH: &str = "edddd0d5869caaa12e29e6996a04f11590280580976a119dbd42c24fa62fe18e";
const LIST_HASH: &str = "06f7c498f856341f467ba1faedf2717fb2c172ae0aff4658a1467cbf46b711f9";
const PKG_LIST_HASH: &str = "587c5db0ae532e1f1f2c0306eb557fe7b7cf89cb854a66f15b7c524d64349781";

fn hash(data: &[u8]) -> String {
    format!("{:x}", Sha256::digest(data))
}

fn layout(list: Vec<u8>, with_package: bool) -> Result<image::Disk> {
    let install = [
        (
            PACKAGE.to_string(),
            Data::Reserved {
                name: PACKAGE,
                len: PACKAGE_LEN,
            },
        ),
        (
            "install-macos.sh".to_owned(),
            Data::Bytes(include_bytes!("../install-macos.sh").to_vec()),
        ),
    ];
    let boot = [
        (
            format!("com.apple.recovery.boot/{RECOVERY}"),
            Data::Reserved {
                name: RECOVERY,
                len: DMG_LEN,
            },
        ),
        (
            "com.apple.recovery.boot/BaseSystem.chunklist".to_owned(),
            Data::Bytes(list),
        ),
    ];
    image::data_disk(&[
        Volume {
            fs: Fs::HfsPlus,
            label: "Installer",
            name: "macOS Installer",
            files: if with_package {
                &install
            } else {
                &install[1..]
            },
        },
        Volume {
            fs: Fs::Fat32,
            label: "RECOVERY",
            name: "macOS Recovery",
            files: &boot,
        },
    ])
}

fn copy_verified(
    input: &mut impl Read,
    mut target: impl Write,
    bytes: u64,
    list: &[u8],
) -> Result<String> {
    let mut sha = Sha256::new();
    let mut total = 0u64;
    let header = list.get(..36).context("分块清单缺少文件头")?;
    let count = usize::try_from(u64::from_le_bytes(header[12..20].try_into()?))?;
    let end = usize::try_from(u64::from_le_bytes(header[28..36].try_into()?))?;
    let (chunks, tail) = list.get(36..end).context("分块范围错误")?.as_chunks::<36>();
    ensure!(tail.is_empty() && chunks.len() == count, "分块数不符");
    let mut data = vec![0; 10 * 1024 * 1024];
    for (i, chunk) in chunks.iter().enumerate() {
        let size = u32::from_le_bytes(chunk[..4].try_into()?) as usize;
        let buf = data.get_mut(..size).context("分块长度不符")?;
        input.read_exact(buf)?;
        ensure!(
            Sha256::digest(&*buf)[..] == chunk[4..],
            "第 {} 块校验失败",
            i + 1
        );
        sha.update(&*buf);
        target.write_all(buf)?;
        total += size as u64;
    }
    ensure!(total == bytes, "分块总长度错误");
    Ok(format!("{:x}", sha.finalize()))
}

fn build(root: &Path, out: &Path, plan: bool, boot_test: bool) -> Result<()> {
    let cache = root.join("artifacts");
    let dmg = cache.join("tahoe/tahoe.dmg");
    let chunklist = fs::read(cache.join("tahoe/tahoe.chunklist"))?;
    let integrity = fs::read(cache.join("offline/InstallAssistant.pkg.integrityDataV1"))?;
    ensure!(
        hash(&chunklist) == LIST_HASH && hash(&integrity) == PKG_LIST_HASH,
        "清单与锁定版本不符"
    );
    let disk = layout(chunklist.clone(), !boot_test)?;
    let pkg = if boot_test {
        0
    } else {
        disk.place(PACKAGE).context("找不到安装包区间")?
    };
    let rec = disk.place(RECOVERY).context("找不到恢复区间")?;
    ensure!(
        (boot_test || pkg + PACKAGE_LEN <= rec)
            && rec + DMG_LEN <= disk.size
            && disk.size % 512 == 0,
        "磁盘布局错误"
    );
    println!("layout {} {pkg} {rec}", disk.size);
    if plan {
        return Ok(());
    }
    let package = cache.join("offline").join(PACKAGE);
    ensure!(
        (boot_test || package.metadata()?.len() == PACKAGE_LEN) && dmg.metadata()?.len() == DMG_LEN,
        "文件不完整"
    );
    ensure!(!out.exists(), "输出已存在，保留原件");
    let temp = http::part_path(out);
    let mut file = OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(true)
        .open(&temp)?;
    let mut pieces = disk.pieces;
    pieces.sort_by_key(|p| p.0);
    let mut cursor = 0;
    let mut digest = String::new();
    for (pos, data) in pieces {
        ensure!(
            pos >= cursor && pos + data.size() <= disk.size,
            "区间相交或超出镜像"
        );
        file.seek(SeekFrom::Start(pos))?;
        cursor = pos + data.size();
        match data {
            Data::Bytes(b) => file.write_all(&b)?,
            Data::Reserved { name: PACKAGE, len } => {
                digest = copy_verified(&mut File::open(&package)?, &mut file, len, &integrity)?;
                println!("package {digest}");
            }
            Data::Reserved {
                name: RECOVERY,
                len,
            } => {
                let sha = copy_verified(&mut File::open(&dmg)?, &mut file, len, &chunklist)?;
                ensure!(sha == DMG_HASH, "恢复环境摘要不符");
                println!("recovery {sha}");
            }
            _ => anyhow::bail!("未知分区内容"),
        }
    }
    file.set_len(disk.size)?;
    file.sync_all()?;
    println!("已写入，逐块回读镜像");
    if !boot_test {
        file.seek(SeekFrom::Start(pkg))?;
        ensure!(
            copy_verified(&mut file, std::io::sink(), PACKAGE_LEN, &integrity)? == digest,
            "安装包回读失败"
        );
    }
    file.seek(SeekFrom::Start(rec))?;
    ensure!(
        copy_verified(&mut file, std::io::sink(), DMG_LEN, &chunklist)? == DMG_HASH,
        "恢复镜像回读失败"
    );
    drop(file);
    fs::rename(temp, out)?;
    println!("完整校验通过 {}", out.display());
    Ok(())
}

fn main() -> Result<()> {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .context("缺少工作目录")?;
    let mut args = std::env::args_os().skip(1);
    let first = args.next().context("缺少输出路径")?;
    let boot_test = first == "--boot-test";
    let output = PathBuf::from(if boot_test {
        args.next().context("缺少试引导镜像路径")?
    } else {
        first
    });
    ensure!(args.next().is_none(), "多余参数");
    build(root, &output, output == Path::new("--plan"), boot_test)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reject_wrong_digest_and_incomplete_lists() -> Result<()> {
        let mut list = vec![0u8; 36];
        list[12..20].copy_from_slice(&1u64.to_le_bytes());
        list[28..36].copy_from_slice(&72u64.to_le_bytes());
        list.extend(3u32.to_le_bytes());
        list.extend(Sha256::digest(b"abc"));
        let copy = |block: &[u8], cnkl: &[u8]| {
            let mut dst = Vec::new();
            let result = copy_verified(&mut &*block, &mut dst, 3, cnkl);
            (result, dst)
        };
        let (result, dst) = copy(b"abc", &list);
        assert_eq!(result?, hash(b"abc"));
        assert_eq!(dst, b"abc");
        for (block, manifest) in [
            (b"abd".as_slice(), &list[..]),
            (b"ab", &list[..]),
            (b"abc", &list[..71]),
            (b"abc", &list[..8]),
        ] {
            let (result, dst) = copy(block, manifest);
            assert!(result.is_err() && dst.is_empty());
        }
        Ok(())
    }

    #[test]
    fn full_size_regions_do_not_overlap() -> Result<()> {
        let mut disk = layout(vec![0; 3600], true)?;
        disk.pieces.sort_by_key(|piece| piece.0);
        let mut end = 0;
        for (at, piece) in disk.pieces {
            assert!(at >= end);
            end = at + piece.size();
        }
        assert_eq!(end, disk.size);
        Ok(())
    }
}
