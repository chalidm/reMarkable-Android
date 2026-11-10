// SPDX-License-Identifier: GPL-3.0-or-later
fn main() {
    println!("cargo:rerun-if-changed=startup.rs");
    let source = std::fs::read_to_string("startup.rs").expect("shared startup model");
    let model = source.split("pub fn decode(").next().unwrap().replace("//!", "//");
    std::fs::write(std::path::Path::new(&std::env::var_os("OUT_DIR").unwrap()).join("startup_model.rs"), model).unwrap();
}
