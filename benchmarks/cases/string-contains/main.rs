fn main() {
    let started = std::time::Instant::now();
    let text = "ryo-benchmark-".repeat(512);
    let mut matches = 0u64;
    for query in 0..10_000 {
        let needle = if query % 2 == 0 {
            "benchmark"
        } else {
            "not-present"
        };
        if text.contains(needle) {
            matches += 1;
        }
    }
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{matches}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
