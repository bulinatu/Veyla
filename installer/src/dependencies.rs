//! Dependency inventory, verification and repair.
//!
//! The signed component manifest is the source of truth. Required Veyla
//! components are downloaded from their immutable release URLs, verified and
//! staged with rollback. Optional AI runtime packs are fetched from their
//! official upstream releases only; they are never bundled with Veyla.

use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File};
use std::io::Write;
use std::path::{Component as PathComponent, Path, PathBuf};

use serde::Deserialize;
use zip::ZipArchive;

use crate::core::{self, Phase, ProgressFn};
use crate::net;

#[derive(Clone, Debug, Deserialize)]
pub struct ComponentManifest {
    pub schema: u32,
    pub product: String,
    pub version: String,
    pub channel: String,
    pub arch: String,
    pub windows: String,
    #[serde(default)]
    pub components: Vec<Component>,
    #[serde(default)]
    pub optional_user_components: Vec<OptionalUserComponent>,
    #[serde(default)]
    pub runtime_packs: Vec<RuntimePack>,
    #[serde(default)]
    pub notes: String,
}

#[derive(Clone, Debug, Deserialize)]
pub struct Component {
    pub id: String,
    pub version: String,
    pub required: bool,
    pub arch: String,
    pub compatibility: String,
    pub description: String,
    #[serde(default)]
    pub license: String,
    #[serde(default)]
    pub dependencies: Vec<String>,
    pub archive: ComponentArchive,
    pub files: Vec<ComponentFile>,
}

#[derive(Clone, Debug, Deserialize)]
pub struct ComponentArchive {
    pub file: String,
    pub url: String,
    pub size: u64,
    pub sha256: String,
}

#[derive(Clone, Debug, Deserialize)]
pub struct ComponentFile {
    pub path: String,
    pub size: u64,
    pub sha256: String,
}

#[derive(Clone, Debug, Deserialize)]
pub struct OptionalUserComponent {
    pub id: String,
    #[serde(default)]
    pub required: bool,
    #[serde(default)]
    pub reason: String,
    #[serde(default)]
    pub source: String,
}

#[derive(Clone, Debug, Deserialize)]
pub struct RuntimePack {
    pub id: String,
    pub version: String,
    pub kind: String,
    pub description: String,
    pub license: String,
    pub source: String,
    pub archive: ComponentArchive,
    #[serde(default)]
    pub notes: String,
}

#[derive(Default)]
struct Plan {
    order: Vec<String>,
    needed: BTreeSet<String>,
    invalid: BTreeMap<String, Vec<String>>,
}

pub fn ensure_from_options(
    opts: &core::Options,
    target: &Path,
    progress: &ProgressFn<'_>,
) -> Result<Option<String>, String> {
    let needs_components = opts.components_manifest.is_some() || opts.components_url.is_some();
    if !needs_components && !opts.install_ai_runtime {
        return Ok(None);
    }
    if !needs_components {
        return Err(
            "--ai-runtime needs a signed component manifest (--components-url or --components-manifest)."
                .into(),
        );
    }
    let cache = cache_dir(opts);
    fs::create_dir_all(&cache)
        .map_err(|e| format!("Cannot create dependency cache {}: {e}", cache.display()))?;
    let (raw, signature) = load_manifest(opts, &cache)?;
    if !core::verify_signed_bytes(&raw, &signature) {
        return Err("The component manifest signature is invalid. Refusing dependency changes.".into());
    }
    let manifest: ComponentManifest = serde_json::from_slice(&raw)
        .map_err(|e| format!("The component manifest is invalid: {e}"))?;
    if manifest.schema != 1 || manifest.product != "Veyla" {
        return Err("Unsupported dependency manifest.".into());
    }
    if manifest.arch != "x64" {
        return Err(format!("Unsupported dependency architecture: {}", manifest.arch));
    }
    let installed = fs::read_to_string(target.join("version.txt"))
        .unwrap_or_default()
        .trim()
        .to_string();
    if !installed.is_empty() && installed != manifest.version {
        return Err(format!(
            "Dependency manifest is {} but the installed app is {}. Run the matching update first.",
            manifest.version, installed
        ));
    }

    let plan = plan_required(target, &manifest)?;
    let mut report = Vec::new();
    if plan.needed.is_empty() {
        report.push("required components already verified".to_string());
    } else {
        for id in &plan.order {
            if !plan.needed.contains(id) {
                continue;
            }
            let component = manifest
                .components
                .iter()
                .find(|c| &c.id == id)
                .ok_or_else(|| format!("Component {id} disappeared from the manifest."))?;
            progress(
                Phase::Installing,
                0.5,
                &format!("Repairing component {} ({})", component.id, component.version),
            );
            apply_component(target, component, &cache, opts)?;
            report.push(format!("repaired {}", component.id));
        }
    }

    if opts.install_ai_runtime {
        for pack in &manifest.runtime_packs {
            match apply_runtime_pack(target, pack, &cache, opts, progress) {
                Ok(true) => report.push(format!("installed AI runtime {}", pack.id)),
                Ok(false) => report.push(format!("AI runtime {} already current", pack.id)),
                Err(error) => {
                    // Optional proprietary runtimes must never make the core
                    // application unusable. Keep the existing runtime and report.
                    core::log(&format!("runtime pack {} not installed: {error}", pack.id));
                    report.push(format!("AI runtime {} unavailable: {error}", pack.id));
                }
            }
        }
    }

    let verified = verify_required(target, &manifest)?;
    if !verified {
        return Err("Dependency verification failed after repair.".into());
    }
    Ok(Some(report.join("; ")))
}

fn cache_dir(opts: &core::Options) -> PathBuf {
    if let Some(path) = &opts.components_cache {
        return path.clone();
    }
    if let Some(local) = std::env::var_os("LOCALAPPDATA") {
        return PathBuf::from(local).join("Veyla").join("dependency-cache");
    }
    std::env::temp_dir().join("VeylaDeps")
}

fn load_manifest(opts: &core::Options, cache: &Path) -> Result<(Vec<u8>, String), String> {
    if let Some(path) = &opts.components_manifest {
        let raw = fs::read(path)
            .map_err(|e| format!("Cannot read component manifest {}: {e}", path.display()))?;
        let sig_path = opts
            .components_signature
            .clone()
            .unwrap_or_else(|| PathBuf::from(format!("{}.sig", path.display())));
        let signature = fs::read_to_string(&sig_path)
            .map_err(|e| format!("Cannot read component signature {}: {e}", sig_path.display()))?;
        return Ok((raw, signature.trim().to_string()));
    }
    let default_url;
    let url = if let Some(url) = opts.components_url.as_deref() {
        url
    } else if opts.install_ai_runtime {
        let version = env!("CARGO_PKG_VERSION");
        default_url = format!(
            "https://github.com/bulinatu/Veyla/releases/download/v{version}/Veyla-Components-{version}.json"
        );
        default_url.as_str()
    } else {
        return Err("No component manifest URL.".into());
    };
    let sig_url = format!("{url}.sig");
    let manifest_path = cache.join("Veyla-Components.json");
    let sig_path = cache.join("Veyla-Components.json.sig");
    core::log(&format!("dependency manifest download: {url}"));
    let raw = net::get(url).map_err(|e| format!("Cannot download component manifest: {e}"))?;
    let signature = net::get(&sig_url)
        .map_err(|e| format!("Cannot download component signature: {e}"))?;
    fs::write(&manifest_path, &raw)
        .map_err(|e| format!("Cannot cache component manifest: {e}"))?;
    fs::write(&sig_path, &signature)
        .map_err(|e| format!("Cannot cache component signature: {e}"))?;
    let text = String::from_utf8(signature)
        .map_err(|_| "Component signature is not UTF-8.".to_string())?;
    Ok((raw, text.trim().to_string()))
}

fn plan_required(target: &Path, manifest: &ComponentManifest) -> Result<Plan, String> {
    let mut plan = Plan::default();
    let by_id: BTreeMap<&str, &Component> =
        manifest.components.iter().map(|c| (c.id.as_str(), c)).collect();
    for component in &manifest.components {
        if !component.required {
            continue;
        }
        let mut bad = Vec::new();
        for file in &component.files {
            let relative = safe_relative(&file.path)
                .ok_or_else(|| format!("Unsafe component path: {}", file.path))?;
            let path = target.join(relative);
            let ok = match fs::metadata(&path) {
                Ok(meta) => {
                    meta.len() == file.size
                        && core::sha256_text(&path)
                            .map(|h| h == file.sha256.to_ascii_lowercase())
                            .unwrap_or(false)
                }
                Err(_) => false,
            };
            if !ok {
                bad.push(file.path.clone());
            }
        }
        if !bad.is_empty() {
            plan.needed.insert(component.id.clone());
            plan.invalid.insert(component.id.clone(), bad);
        }
        visit(component, &by_id, &mut BTreeSet::new(), &mut plan.order)?;
    }
    Ok(plan)
}

fn visit(
    component: &Component,
    by_id: &BTreeMap<&str, &Component>,
    visiting: &mut BTreeSet<String>,
    order: &mut Vec<String>,
) -> Result<(), String> {
    if order.contains(&component.id) {
        return Ok(());
    }
    if !visiting.insert(component.id.clone()) {
        return Err(format!("Dependency cycle at {}", component.id));
    }
    for dep in &component.dependencies {
        let child = by_id
            .get(dep.as_str())
            .ok_or_else(|| format!("Component {} needs missing dependency {dep}.", component.id))?;
        visit(child, by_id, visiting, order)?;
    }
    visiting.remove(&component.id);
    order.push(component.id.clone());
    Ok(())
}

fn verify_required(target: &Path, manifest: &ComponentManifest) -> Result<bool, String> {
    for component in &manifest.components {
        if !component.required {
            continue;
        }
        for file in &component.files {
            let relative = safe_relative(&file.path)
                .ok_or_else(|| format!("Unsafe component path: {}", file.path))?;
            let path = target.join(relative);
            let meta = match fs::metadata(&path) {
                Ok(meta) => meta,
                Err(_) => return Ok(false),
            };
            if meta.len() != file.size {
                return Ok(false);
            }
            if core::sha256_text(&path)
                .map_err(|e| format!("Cannot hash {}: {e}", path.display()))?
                != file.sha256.to_ascii_lowercase()
            {
                return Ok(false);
            }
        }
    }
    Ok(true)
}

fn apply_component(
    target: &Path,
    component: &Component,
    cache: &Path,
    opts: &core::Options,
) -> Result<(), String> {
    let archive = ensure_archive(&component.archive, cache, opts, &component.id)?;
    let stage = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-deps-stage-{}", std::process::id()))
        .join(&component.id);
    let backup = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-deps-backup-{}", std::process::id()))
        .join(&component.id);
    let _ = fs::remove_dir_all(&stage);
    let _ = fs::remove_dir_all(&backup);
    fs::create_dir_all(&stage)
        .map_err(|e| format!("Cannot create component staging: {e}"))?;
    fs::create_dir_all(&backup).map_err(|e| format!("Cannot create rollback folder: {e}"))?;

    extract_component(&archive, component, &stage)?;
    let mut created = Vec::new();
    let result = (|| -> Result<(), String> {
        for file in &component.files {
            let relative = safe_relative(&file.path).ok_or("Unsafe component path")?;
            let dest = target.join(&relative);
            if dest.exists() {
                let b = backup.join(&relative);
                if let Some(parent) = b.parent() {
                    fs::create_dir_all(parent).map_err(|e| format!("Cannot back up: {e}"))?;
                }
                fs::copy(&dest, &b).map_err(|e| format!("Cannot back up {}: {e}", dest.display()))?;
            } else {
                created.push(dest.clone());
            }
            let source = stage.join(&relative);
            let parent = dest.parent().ok_or("Invalid destination")?;
            fs::create_dir_all(parent)
                .map_err(|e| format!("Cannot create {}: {e}", parent.display()))?;
            atomic_move(&source, &dest)?;
        }
        for file in &component.files {
            let relative = safe_relative(&file.path).ok_or("Unsafe component path")?;
            let path = target.join(relative);
            if core::sha256_text(&path).map_err(|e| format!("Cannot verify: {e}"))?
                != file.sha256.to_ascii_lowercase()
            {
                return Err(format!("Component {} failed verification.", component.id));
            }
        }
        Ok(())
    })();
    if let Err(error) = result {
        for path in created.iter().rev() {
            let _ = fs::remove_file(path);
        }
        restore_tree(&backup, target);
        let _ = fs::remove_dir_all(&stage);
        let _ = fs::remove_dir_all(&backup);
        return Err(error);
    }
    let _ = fs::remove_dir_all(&stage);
    let _ = fs::remove_dir_all(&backup);
    Ok(())
}

fn ensure_archive(
    archive: &ComponentArchive,
    cache: &Path,
    opts: &core::Options,
    label: &str,
) -> Result<PathBuf, String> {
    let path = cache.join(&archive.file);
    if archive_matches(&path, archive) {
        return Ok(path);
    }
    if opts.offline_components {
        return Err(format!(
            "{} is not present in the offline component cache.",
            archive.file
        ));
    }
    core::log(&format!("dependency download: {label} {}", archive.url));
    net::download_with_progress(&archive.url, &path, |_, _| true)
        .map_err(|e| format!("Cannot download {}: {e}", archive.file))?;
    if !archive_matches(&path, archive) {
        let _ = fs::remove_file(&path);
        return Err(format!("{} failed size/SHA-256 verification.", archive.file));
    }
    Ok(path)
}

fn archive_matches(path: &Path, archive: &ComponentArchive) -> bool {
    let Ok(meta) = fs::metadata(path) else {
        return false;
    };
    meta.len() == archive.size
        && core::sha256_text(path)
            .map(|h| h == archive.sha256.to_ascii_lowercase())
            .unwrap_or(false)
}

fn extract_component(archive: &Path, component: &Component, stage: &Path) -> Result<(), String> {
    let file = File::open(archive).map_err(|e| format!("Cannot open {}: {e}", archive.display()))?;
    let mut zip = ZipArchive::new(file).map_err(|e| format!("Component archive is damaged: {e}"))?;
    let expected: BTreeMap<&str, &ComponentFile> =
        component.files.iter().map(|f| (f.path.as_str(), f)).collect();
    let mut seen = BTreeSet::new();
    for index in 0..zip.len() {
        let mut entry = zip
            .by_index(index)
            .map_err(|e| format!("Cannot read component archive: {e}"))?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().replace('\\', "/");
        let expected_file = match expected.get(name.as_str()) {
            Some(file) => *file,
            None => continue,
        };
        let relative = safe_relative(&name).ok_or_else(|| format!("Unsafe archive path: {name}"))?;
        let dest = stage.join(&relative);
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("Cannot create staging: {e}"))?;
        }
        let mut out = File::create(&dest)
            .map_err(|e| format!("Cannot write staged {}: {e}", dest.display()))?;
        std::io::copy(&mut entry, &mut out).map_err(|e| format!("Cannot extract {name}: {e}"))?;
        out.flush().ok();
        let size = fs::metadata(&dest).map(|m| m.len()).unwrap_or(0);
        let hash = core::sha256_text(&dest)
            .map_err(|e| format!("Cannot hash staged {}: {e}", dest.display()))?;
        if size != expected_file.size || hash != expected_file.sha256.to_ascii_lowercase() {
            return Err(format!("Component file {name} failed verification."));
        }
        seen.insert(name);
    }
    for file in &component.files {
        if !seen.contains(&file.path) {
            return Err(format!("Component archive is missing {}.", file.path));
        }
    }
    Ok(())
}

fn apply_runtime_pack(
    target: &Path,
    pack: &RuntimePack,
    cache: &Path,
    opts: &core::Options,
    progress: &ProgressFn<'_>,
) -> Result<bool, String> {
    let nr_root = target.join("nr");
    let nr = nr_root.join("native");
    let marker = nr.join(format!("veyla-runtime-{}.json", pack.id));
    if runtime_pack_current(&marker, pack, target) {
        return Ok(false);
    }
    let archive = ensure_archive(&pack.archive, cache, opts, &pack.id)?;
    let stage_root = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-ai-stage-{}", std::process::id()));
    let backup_root = target
        .parent()
        .unwrap_or_else(|| Path::new("C:\\"))
        .join(format!(".veyla-ai-backup-{}", std::process::id()));
    let _ = fs::remove_dir_all(&stage_root);
    let _ = fs::remove_dir_all(&backup_root);
    fs::create_dir_all(&stage_root).map_err(|e| format!("Cannot create AI staging: {e}"))?;
    fs::create_dir_all(&backup_root).map_err(|e| format!("Cannot create AI rollback: {e}"))?;

    // Keep existing user files (notably dlssg_sm86.ini) by starting from a copy.
    if nr_root.exists() {
        copy_tree(&nr_root, &stage_root.join("nr"))?;
    } else {
        fs::create_dir_all(stage_root.join("nr").join("native"))
            .map_err(|e| format!("Cannot create AI staging: {e}"))?;
    }
    let stage_nr = stage_root.join("nr").join("native");
    progress(Phase::Installing, 0.6, &format!("Installing {} {}", pack.id, pack.version));
    let (pack_files, root_files) = match pack.kind.as_str() {
        "neuralscreen" => {
            extract_neuralscreen(&archive, &stage_nr)?;
            (
                collect_named_runtime_files(
                    &stage_nr,
                    &[
                        "nvngx.dll",
                        "nvngx_dlssnr.dll",
                        "nvngx.dll_ns-forwarder.dll",
                        "Spout.dll",
                        "SpoutDX.dll",
                        "neuralscreen.ico",
                        "libraries/README.md",
                    ],
                )?,
                Vec::new(),
            )
        }
        "dlssg-sm86" => {
            extract_dlssg(&archive, &stage_nr, target, &stage_root)?;
            (
                collect_runtime_tree(&stage_nr, &stage_nr.join("fg"))?,
                collect_named_runtime_files(&stage_root, &["nvngx_dlssg.dll"])?,
            )
        }
        other => return Err(format!("Unknown runtime pack kind: {other}")),
    };
    write_runtime_marker(&stage_nr, pack, &pack_files, &root_files)?;
    write_runtime_manifest(&stage_nr)?;

    // Swap the whole nr tree so a failure cannot leave a half-merged runtime.
    let nr_backup = backup_root.join("nr");
    if nr_root.exists() {
        fs::create_dir_all(&backup_root).map_err(|e| format!("Cannot create AI backup: {e}"))?;
        fs::rename(&nr_root, &nr_backup)
            .map_err(|e| format!("Cannot back up nr runtime: {e}"))?;
    }
    if let Err(error) = fs::rename(stage_root.join("nr"), &nr_root) {
        if nr_backup.exists() {
            let _ = fs::rename(&nr_backup, &nr_root);
        }
        let _ = fs::remove_dir_all(&stage_root);
        let _ = fs::remove_dir_all(&backup_root);
        return Err(format!("Cannot install nr runtime: {error}"));
    }
    let staged_fg_runtime = stage_root.join("nvngx_dlssg.dll");
    if staged_fg_runtime.exists() {
        let dest = target.join("nvngx_dlssg.dll");
        let backup = backup_root.join("nvngx_dlssg.dll");
        if dest.exists() {
            let _ = fs::copy(&dest, &backup);
        }
        if let Err(error) = atomic_move(&staged_fg_runtime, &dest) {
            if nr_backup.exists() {
                let _ = fs::remove_dir_all(&nr_root);
                let _ = fs::rename(&nr_backup, &nr_root);
            }
            let _ = fs::remove_dir_all(&stage_root);
            let _ = fs::remove_dir_all(&backup_root);
            return Err(format!("Cannot stage nvngx_dlssg.dll: {error}"));
        }
    }
    let _ = fs::remove_dir_all(&stage_root);
    let _ = fs::remove_dir_all(&backup_root);
    Ok(true)
}

fn runtime_pack_current(marker: &Path, pack: &RuntimePack, target: &Path) -> bool {
    let Ok(text) = fs::read_to_string(marker) else {
        return false;
    };
    let Ok(value) = serde_json::from_str::<serde_json::Value>(&text) else {
        return false;
    };
    let id_ok = value.get("id").and_then(|v| v.as_str()) == Some(pack.id.as_str());
    let hash_ok = value.get("archive_sha256").and_then(|v| v.as_str())
        == Some(pack.archive.sha256.as_str());
    let files_ok = match pack.kind.as_str() {
        "neuralscreen" => target.join("nr\\native\\nvngx.dll").exists()
            && target.join("nr\\native\\nvngx_dlssnr.dll").exists(),
        "dlssg-sm86" => target.join("nr\\native\\fg\\version.dll").exists()
            && target.join("nr\\native\\fg\\dlssg_sm86.ini").exists()
            && target.join("nvngx_dlssg.dll").exists(),
        _ => false,
    };
    if !id_ok || !hash_ok || !files_ok {
        return false;
    }
    let nr = target.join("nr").join("native");
    let files_ok = value
        .get("files")
        .and_then(|v| v.as_array())
        .map(|files| runtime_file_array_ok(&nr, files))
        .unwrap_or(false);
    let root_ok = value
        .get("root_files")
        .and_then(|v| v.as_array())
        .map(|files| runtime_file_array_ok(target, files))
        .unwrap_or(true);
    files_ok && root_ok
}

fn runtime_file_array_ok(base: &Path, files: &[serde_json::Value]) -> bool {
    for file in files {
        let (Some(path), Some(size), Some(hash)) = (
            file.get("path").and_then(|v| v.as_str()),
            file.get("size").and_then(|v| v.as_u64()),
            file.get("sha256").and_then(|v| v.as_str()),
        ) else {
            return false;
        };
        let Some(relative) = safe_relative(path) else {
            return false;
        };
        let path = base.join(relative);
        let Ok(meta) = fs::metadata(&path) else {
            return false;
        };
        if meta.len() != size {
            return false;
        }
        if core::sha256_text(&path)
            .map(|actual| actual != hash.to_ascii_lowercase())
            .unwrap_or(true)
        {
            return false;
        }
    }
    true
}

fn collect_named_runtime_files(
    base: &Path,
    paths: &[&str],
) -> Result<Vec<serde_json::Value>, String> {
    let mut files = Vec::new();
    for relative in paths {
        let path = base.join(relative.replace('/', "\\"));
        if !path.exists() {
            continue;
        }
        let hash = core::sha256_text(&path).map_err(|e| format!("Cannot hash runtime: {e}"))?;
        let size = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
        files.push(serde_json::json!({
            "path": relative,
            "size": size,
            "sha256": hash,
        }));
    }
    Ok(files)
}

fn collect_runtime_tree(base: &Path, root: &Path) -> Result<Vec<serde_json::Value>, String> {
    let mut paths = Vec::new();
    walk(root, root, &mut paths)?;
    let mut files = Vec::new();
    for relative in paths {
        if relative.contains("\\logs\\") || relative.starts_with("logs\\") {
            continue;
        }
        let path = root.join(&relative);
        let full_relative = path
            .strip_prefix(base)
            .map_err(|_| "Runtime path mismatch".to_string())?
            .to_string_lossy()
            .replace('\\', "/");
        let hash = core::sha256_text(&path).map_err(|e| format!("Cannot hash runtime: {e}"))?;
        let size = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
        files.push(serde_json::json!({
            "path": full_relative,
            "size": size,
            "sha256": hash,
        }));
    }
    Ok(files)
}

fn extract_neuralscreen(archive: &Path, stage_nr: &Path) -> Result<(), String> {
    let file = File::open(archive).map_err(|e| format!("Cannot open {}: {e}", archive.display()))?;
    let mut zip = ZipArchive::new(file).map_err(|e| format!("Runtime archive is damaged: {e}"))?;
    let allowed = [
        "native/nvngx.dll",
        "native/nvngx_dlssnr.dll",
        "native/nvngx.dll_ns-forwarder.dll",
        "native/Spout.dll",
        "native/SpoutDX.dll",
        "native/neuralscreen.ico",
        "native/libraries/README.md",
    ];
    let mut found = 0usize;
    for index in 0..zip.len() {
        let mut entry = zip.by_index(index).map_err(|e| format!("Cannot read runtime: {e}"))?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().replace('\\', "/");
        if !allowed.contains(&name.as_str()) {
            continue;
        }
        let rel = name.strip_prefix("native/").unwrap_or(&name);
        let dest = stage_nr.join(rel);
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("Cannot create NR staging: {e}"))?;
        }
        let mut out = File::create(&dest).map_err(|e| format!("Cannot write {}: {e}", dest.display()))?;
        std::io::copy(&mut entry, &mut out).map_err(|e| format!("Cannot extract NR: {e}"))?;
        found += 1;
    }
    if !stage_nr.join("nvngx.dll").exists() || !stage_nr.join("nvngx_dlssnr.dll").exists() {
        return Err("NeuralScreen archive is missing nvngx.dll or nvngx_dlssnr.dll.".into());
    }
    if found < 2 {
        return Err("NeuralScreen archive did not contain the expected native files.".into());
    }
    Ok(())
}

fn extract_dlssg(archive: &Path, stage_nr: &Path, target: &Path, stage_root: &Path) -> Result<(), String> {
    let fg = stage_nr.join("fg");
    fs::create_dir_all(&fg).map_err(|e| format!("Cannot create FG staging: {e}"))?;
    let file = File::open(archive).map_err(|e| format!("Cannot open {}: {e}", archive.display()))?;
    let mut zip = ZipArchive::new(file).map_err(|e| format!("Runtime archive is damaged: {e}"))?;
    let mut found = 0usize;
    for index in 0..zip.len() {
        let mut entry = zip.by_index(index).map_err(|e| format!("Cannot read runtime: {e}"))?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().replace('\\', "/");
        let rel = if name == "version.dll" || name == "dlssg_sm86.ini" {
            name.as_str()
        } else if name.starts_with("dlssg_sm86/") {
            if name.starts_with("dlssg_sm86/logs/") || name.starts_with("dlssg_sm86/xefg/")
                || name.starts_with("dlssg_sm86/sr/")
            {
                continue;
            }
            &name
        } else {
            continue;
        };
        let dest = fg.join(rel);
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("Cannot create FG staging: {e}"))?;
        }
        let mut out = File::create(&dest).map_err(|e| format!("Cannot write {}: {e}", dest.display()))?;
        std::io::copy(&mut entry, &mut out).map_err(|e| format!("Cannot extract FG: {e}"))?;
        found += 1;
    }
    if found < 4
        || !fg.join("version.dll").exists()
        || !fg.join("dlssg_sm86.ini").exists()
        || !fg.join("dlssg_sm86\\runtime\\nvngx_dlssg.dll").exists()
    {
        return Err("DLSSG-SM86 archive is incomplete.".into());
    }
    fs::create_dir_all(fg.join("dlssg_sm86").join("logs"))
        .map_err(|e| format!("Cannot create FG log folder: {e}"))?;
    // Preserve a user-edited INI if it already exists.
    let existing_ini = target.join("nr\\native\\fg\\dlssg_sm86.ini");
    if existing_ini.exists() {
        let _ = fs::copy(&existing_ini, fg.join("dlssg_sm86.ini"));
    }
    let runtime = fg.join("dlssg_sm86\\runtime\\nvngx_dlssg.dll");
    fs::copy(&runtime, stage_root.join("nvngx_dlssg.dll"))
        .map_err(|e| format!("Cannot stage nvngx_dlssg.dll: {e}"))?;
    Ok(())
}

fn write_runtime_marker(
    stage_nr: &Path,
    pack: &RuntimePack,
    files: &[serde_json::Value],
    root_files: &[serde_json::Value],
) -> Result<(), String> {
    let value = serde_json::json!({
        "id": pack.id,
        "version": pack.version,
        "kind": pack.kind,
        "archive_sha256": pack.archive.sha256,
        "source": pack.source,
        "license": pack.license,
        "files": files,
        "root_files": root_files,
    });
    fs::write(
        stage_nr.join(format!("veyla-runtime-{}.json", pack.id)),
        format!("{value}\n"),
    )
    .map_err(|e| format!("Cannot write runtime marker: {e}"))
}

fn write_runtime_manifest(stage_nr: &Path) -> Result<(), String> {
    let mut lines = vec!["VEYLA-AI-RUNTIME-MANIFEST 1".to_string()];
    let mut files = Vec::new();
    walk(stage_nr, stage_nr, &mut files)?;
    files.sort();
    for relative in files {
        if relative.ends_with(".log")
            || relative.ends_with(".ini")
            || relative.ends_with(".json")
            || relative.ends_with(".txt")
            || relative.contains("\\logs\\")
            || relative.starts_with("logs\\")
        {
            continue;
        }
        let path = stage_nr.join(&relative);
        let hash = core::sha256_text(&path).map_err(|e| format!("Cannot hash runtime: {e}"))?;
        let size = fs::metadata(&path).map(|m| m.len()).unwrap_or(0);
        lines.push(format!("file {hash} {size} {}", relative.replace('\\', "/")));
    }
    fs::write(stage_nr.join("veyla-runtime-manifest.txt"), lines.join("\n") + "\n")
        .map_err(|e| format!("Cannot write runtime manifest: {e}"))
}

fn walk(root: &Path, dir: &Path, out: &mut Vec<String>) -> Result<(), String> {
    for entry in fs::read_dir(dir).map_err(|e| format!("Cannot read {}: {e}", dir.display()))? {
        let entry = entry.map_err(|e| format!("Cannot read runtime: {e}"))?;
        let path = entry.path();
        if path.is_dir() {
            walk(root, &path, out)?;
        } else if let Ok(relative) = path.strip_prefix(root) {
            out.push(relative.to_string_lossy().into_owned());
        }
    }
    Ok(())
}

fn copy_tree(source: &Path, dest: &Path) -> Result<(), String> {
    fs::create_dir_all(dest).map_err(|e| format!("Cannot create {}: {e}", dest.display()))?;
    for entry in fs::read_dir(source).map_err(|e| format!("Cannot read {}: {e}", source.display()))? {
        let entry = entry.map_err(|e| format!("Cannot read runtime: {e}"))?;
        let from = entry.path();
        let to = dest.join(entry.file_name());
        if from.is_dir() {
            copy_tree(&from, &to)?;
        } else {
            if let Some(parent) = to.parent() {
                fs::create_dir_all(parent).ok();
            }
            fs::copy(&from, &to).map_err(|e| format!("Cannot copy {}: {e}", from.display()))?;
        }
    }
    Ok(())
}

fn restore_tree(backup: &Path, target: &Path) {
    if !backup.exists() {
        return;
    }
    let mut files = Vec::new();
    let _ = walk(backup, backup, &mut files);
    for relative in files {
        let source = backup.join(&relative);
        let dest = target.join(&relative);
        if let Some(parent) = dest.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let _ = fs::copy(&source, &dest);
    }
}

fn atomic_move(source: &Path, target: &Path) -> Result<(), String> {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::Storage::FileSystem::{
        MoveFileExW, MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH,
    };
    fn wide(path: &Path) -> Vec<u16> {
        path.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
    }
    let source_w = wide(source);
    let target_w = wide(target);
    let ok = unsafe {
        MoveFileExW(
            source_w.as_ptr(),
            target_w.as_ptr(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if ok == 0 {
        Err(format!(
            "Cannot replace {}: {}",
            target.display(),
            std::io::Error::last_os_error()
        ))
    } else {
        Ok(())
    }
}

fn safe_relative(path: &str) -> Option<PathBuf> {
    let normalized = path.replace('\\', "/");
    if normalized.is_empty() || normalized.starts_with('/') || normalized.contains(':') {
        return None;
    }
    let mut out = PathBuf::new();
    for part in Path::new(&normalized).components() {
        match part {
            PathComponent::Normal(value) => out.push(value),
            PathComponent::CurDir => {}
            _ => return None,
        }
    }
    if out.as_os_str().is_empty() { None } else { Some(out) }
}
