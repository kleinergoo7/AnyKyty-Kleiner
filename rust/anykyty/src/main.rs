fn main() {
    if let Err(error) = anykyty::run() {
        eprintln!("error: {error:#}");
        std::process::exit(1);
    }
}
