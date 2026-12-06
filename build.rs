fn main() -> std::io::Result<()> {
    println!("cargo:rerun-if-changed=assets/cablescreen.ico");
    #[cfg(windows)]
    winresource::WindowsResource::new()
        .set_icon("assets/cablescreen.ico")
        .compile()?;
    Ok(())
}
