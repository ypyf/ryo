use std::fmt::Write;

fn main() {
    let started = std::time::Instant::now();
    let payload = "format-".repeat(2);
    let mut checksum = 0u64;
    let mut formatted = String::with_capacity(64);
    for value in 0..1_000_000 {
        formatted.clear();
        write!(formatted, "{value}:{payload}:{}\n", value * 3 + 1).unwrap();
        checksum += formatted.bytes().map(u64::from).sum::<u64>();
    }
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{checksum}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
