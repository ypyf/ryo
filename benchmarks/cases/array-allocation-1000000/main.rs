fn main() {
    let started = std::time::Instant::now();
    let values = Vec::<i64>::with_capacity(1_000_000);
    std::hint::black_box(&values);
    let result = values.capacity();
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{result}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
