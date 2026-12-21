fn main() {
    let mut values = vec![0i64; 1_000_000];
    for i in 0..values.len() {
        values[i] = i as i64;
    }
    let mut total = 0i64;
    for value in values {
        total += value;
    }
    println!("{}", total);
}
