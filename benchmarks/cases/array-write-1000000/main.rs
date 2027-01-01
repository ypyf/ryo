fn main() {
    let started = std::time::Instant::now();
    let mut values = vec![0i64; 1_000_000];
    for i in 0..values.len() {
        values[i] = i as i64;
    }
    let result = values[999_999];
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{result}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
