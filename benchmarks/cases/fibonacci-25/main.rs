fn fib(n: i64) -> i64 {
    if n <= 1 { return n; }
    fib(n - 1) + fib(n - 2)
}

fn main() {
    let started = std::time::Instant::now();
    let result = fib(25);
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{result}");
    eprintln!("rust_timer_ns={elapsed_ns}");
}
