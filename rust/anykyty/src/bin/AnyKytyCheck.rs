fn main() {
    if let Err(error) = anykyty::gui::diag() {
        eprintln!("error: {error:#}");
        std::process::exit(1);
    }
}
