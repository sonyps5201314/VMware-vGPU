fn main() {
    let out = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .join("target/encoder");
    let os = std::env::var("CARGO_CFG_TARGET_OS").unwrap();
    let (dir, file, cpp) = match os.as_str() {
        "windows" => ("windows", "vgpu_encoder.lib", "msvcprt"),
        "macos" => ("darwin", "libvgpu_encoder.a", "c++"),
        _ => panic!("未支持的客体平台 {os}"),
    };
    let lib = out.join(dir).join(file);
    if !lib.is_file() {
        panic!("缺少 {}，请先执行 scripts/build-encoder.ps1", lib.display())
    }
    println!("cargo:rerun-if-changed={}", lib.display());
    println!("cargo:rustc-link-search=native={}", out.join(dir).display());
    println!("cargo:rustc-link-lib=static=vgpu_encoder");
    println!("cargo:rustc-link-lib=dylib={cpp}");
}
