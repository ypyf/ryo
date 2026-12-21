fn main() {
    let values = Vec::<i64>::with_capacity(1_000_000);
    std::hint::black_box(&values);
    println!("{}", 1_000_000);
}
