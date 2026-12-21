fn main() {
    let mut total: i64 = 0;
    for n in 1..=100_000 {
        if n % 15 == 0 { total += 3; }
        else if n % 3 == 0 { total += 1; }
        else if n % 5 == 0 { total += 2; }
        else { total += n; }
    }
    println!("{}", total);
}
