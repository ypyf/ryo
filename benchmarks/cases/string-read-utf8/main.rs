fn main() {
    let started = std::time::Instant::now();
    let text = "Ryo UTF-8: café, 東京, 😀-".repeat(256);
    let mut checksum = 0u64;
    for _ in 0..10_000 {
        checksum += text.chars().map(|character| character as u64).sum::<u64>();
    }
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{checksum}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
