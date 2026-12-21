fn main() {
    let mut values = vec![0i64; 1_000_000];
    for i in 0..values.len() {
        values[i] = i as i64;
    }
    println!("{}", values[999_999]);
}
