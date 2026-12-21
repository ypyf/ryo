use std::collections::HashMap;

fn main() {
    let mut values = HashMap::new();
    for key in 0u64..100_000 {
        values.insert(key, key * 3 + 1);
    }
    println!("{}", values.len());
}
