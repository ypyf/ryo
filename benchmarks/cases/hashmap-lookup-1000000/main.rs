use std::collections::HashMap;

fn main() {
    let mut values = HashMap::with_capacity(1_000_000);
    for key in 0u64..1_000_000 {
        values.insert(key, key * 3 + 1);
    }
    let mut total = 0u64;
    for key in 0u64..1_000_000 {
        total += values.get(&key).copied().unwrap_or(0);
    }
    println!("{}", total);
}
