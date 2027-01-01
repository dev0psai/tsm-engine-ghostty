{
  "targets": [{
    "target_name": "ghostty_vt",
    "sources": ["native/addon.c"],
    "conditions": [
      ["OS=='mac'", {
        "include_dirs": ["vendor/ghostty-vt.xcframework/macos-arm64_x86_64/Headers"],
        "libraries": ["<(module_root_dir)/vendor/ghostty-vt.xcframework/macos-arm64_x86_64/libghostty-vt.a"],
        "xcode_settings": { "MACOSX_DEPLOYMENT_TARGET": "13.0", "OTHER_CFLAGS": ["-O2", "-std=c11"] }
      }],
      ["OS=='linux'", {
        "include_dirs": ["vendor/include"],
        "libraries": ["<(module_root_dir)/vendor/lib/libghostty-vt.a"],
        "cflags": ["-O2", "-std=c11"]
      }],
      ["OS=='win'", {
        "include_dirs": ["vendor/include"],
        "libraries": ["<(module_root_dir)/vendor/lib/ghostty-vt.lib"],
        "copies": [{ "destination": "<(PRODUCT_DIR)", "files": ["<(module_root_dir)/vendor/bin/ghostty-vt.dll"] }]
      }]
    ]
  }]
}
