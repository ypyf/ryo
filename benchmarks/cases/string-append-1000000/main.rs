fn main() {
    let mut text = String::new();
    for _ in 0..1_000_000 {
        text.push_str("ryo-");
    }

    let checksum = text.len() as u64 + text.bytes().map(u64::from).sum::<u64>();
    println!("{checksum}");
}
