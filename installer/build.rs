fn main() {
    println!("cargo:rerun-if-changed=app.rc");
    println!("cargo:rerun-if-changed=bootstrap.rc");
    println!("cargo:rerun-if-changed=app.manifest");
    println!("cargo:rerun-if-changed=../ui/assets/app.ico");
    let bootstrap_manifest = std::env::var_os("CARGO_FEATURE_BOOTSTRAP_MANIFEST").is_some();
    if bootstrap_manifest {
        // The bootstrap links no GPUI, so it has no toolkit manifest. Embed the
        // Common Controls v6 / Per-Monitor V2 manifest and suppress the
        // linker-generated one to avoid a duplicate resource.
        println!("cargo:rustc-link-arg=/MANIFEST:NO");
    }
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        let resource = if bootstrap_manifest {
            "bootstrap.rc"
        } else {
            "app.rc"
        };
        embed_resource::compile(resource, embed_resource::NONE)
            .manifest_optional()
            .unwrap();
    }
}
