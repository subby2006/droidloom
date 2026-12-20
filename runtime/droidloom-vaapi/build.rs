fn main() {
    if std::env::var_os("CARGO_FEATURE_VAAPI").is_none() {
        return;
    }
    let mut build = cc::Build::new();
    build.cpp(true).std("c++17").file("src/decoder.cpp");
    for library in ["libavcodec", "libavutil", "libva"] {
        let dependency = pkg_config::Config::new()
            .cargo_metadata(false)
            .probe(library)
            .unwrap();
        for include in dependency.include_paths {
            build.include(include);
        }
    }
    build.warnings(true).compile("droidloom_vaapi_decoder");
    // --as-needed linkers need dependent shared libraries after this archive.
    for library in ["libavcodec", "libavutil", "libva"] {
        pkg_config::Config::new().probe(library).unwrap();
    }
    println!("cargo:rerun-if-changed=src/decoder.cpp");
}
