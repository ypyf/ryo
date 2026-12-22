use std::collections::HashMap;

fn main() {
    let mut values = HashMap::with_capacity(1_000_000);
    for key in 0u64..1_000_000 {
        values.insert(key, key * 3 + 1);
    }
    println!("{}", values.len());
}
