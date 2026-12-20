//! Stage the focused Android VA-API service with its vendor dependency closure.
//! Build with rustc. Platform LLNDK libraries remain supplied by Android itself.
use std::collections::{BTreeSet, VecDeque};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode};

const SERVICE: &str = "bin/hw/android.hardware.media.c2-service.droidloom-vaapi";
const PLATFORM: &[&str] = &[
    "libc.so",
    "libm.so",
    "libdl.so",
    "liblog.so",
    "libbinder_ndk.so",
    "libnativewindow.so",
    "libsync.so",
    "libvndksupport.so",
    "libEGL.so",
    "libGLESv1_CM.so",
    "libGLESv2.so",
    "libGLESv3.so",
    "libvulkan.so",
];

fn copy(source: &Path, dest: &Path) -> Result<(), Box<dyn std::error::Error>> {
    fs::create_dir_all(dest.parent().ok_or("destination has no parent")?)?;
    fs::copy(source, dest)?;
    fs::set_permissions(dest, fs::metadata(source)?.permissions())?;
    Ok(())
}

fn run() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<PathBuf> = std::env::args_os().skip(1).map(PathBuf::from).collect();
    if args.len() != 3 {
        return Err("usage: droidloom-vaapi-bundle REPO PRODUCT_OUT NEW_BUNDLE_DIR".into());
    }
    let repo = &args[0];
    let vendor = args[1].join("vendor");
    let bundle = &args[2];
    if bundle.exists() {
        return Err("bundle directory must be new".into());
    }
    let readelf = std::env::var_os("READELF").unwrap_or_else(|| "llvm-readelf".into());
    let mut queue = VecDeque::from([SERVICE.to_owned()]);
    let mut copied = BTreeSet::new();
    let mut platform = BTreeSet::new();
    // Resolve vendor libraries before platform imports, preserving their Android
    // install paths. Missing non-platform dependencies fail artifact creation.
    while let Some(relative) = queue.pop_front() {
        if !copied.insert(relative.clone()) {
            continue;
        }
        let source = vendor.join(&relative);
        let output = Command::new(&readelf)
            .arg("--dynamic")
            .arg(&source)
            .output()?;
        if !output.status.success() {
            return Err(format!(
                "readelf failed for {}: {}",
                source.display(),
                String::from_utf8_lossy(&output.stderr)
            )
            .into());
        }
        for line in std::str::from_utf8(&output.stdout)?
            .lines()
            .filter(|l| l.contains("(NEEDED)"))
        {
            let name = line
                .split_once('[')
                .and_then(|(_, s)| s.split_once(']'))
                .map(|(s, _)| s)
                .ok_or("invalid readelf NEEDED entry")?;
            if name.contains('/') || name.is_empty() {
                return Err("invalid shared library name".into());
            }
            let library = format!("lib64/{name}");
            if vendor.join(&library).is_file() {
                queue.push_back(library);
            } else if PLATFORM.contains(&name) {
                platform.insert(name.to_owned());
            } else {
                return Err(
                    format!("missing vendor dependency {name} required by {relative}").into(),
                );
            }
        }
        copy(&source, &bundle.join("vendor").join(&relative))?;
    }
    for relative in [
        "etc/init/droidloom-vaapi-c2.rc",
        "etc/vintf/manifest/droidloom-vaapi-c2.xml",
    ] {
        copy(
            &vendor.join(relative),
            &bundle.join("vendor").join(relative),
        )?;
    }
    // PRODUCT_COPY_FILES is not materialized by the focused module target.
    copy(
        &repo.join("android/device/droidloom_x86_64/media_codecs_vaapi.xml"),
        &bundle.join("vendor/etc/media_codecs_c2.xml"),
    )?;
    let manifest = format!(
        "Vendor ELF files\n{}\n\nAndroid platform imports\n{}\n",
        copied.into_iter().collect::<Vec<_>>().join("\n"),
        platform.into_iter().collect::<Vec<_>>().join("\n")
    );
    fs::write(bundle.join("dependencies.txt"), manifest)?;
    println!("Staged Android VA-API bundle at {}", bundle.display());
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("VA-API bundle failed: {error}");
            ExitCode::FAILURE
        }
    }
}
