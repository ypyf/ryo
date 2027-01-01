fn main() {
    let started = std::time::Instant::now();
    let left = "LEFT----".repeat(4);
    let right = "RIGHT---".repeat(4);
    let mut total = 0u64;
    for iteration in 0..1_000_000 {
        let joined = [left.as_str(), right.as_str()].concat();
        total += joined.len() as u64 + joined.as_bytes()[iteration % joined.len()] as u64;
    }
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{total}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
