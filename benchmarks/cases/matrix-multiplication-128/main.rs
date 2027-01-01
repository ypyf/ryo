fn main() {
    let started = std::time::Instant::now();
    const SIZE: usize = 128;
    let mut a = vec![0i64; SIZE * SIZE];
    let mut b = vec![0i64; SIZE * SIZE];
    let mut c = vec![0i64; SIZE * SIZE];
    for row in 0..SIZE {
        for column in 0..SIZE {
            a[row * SIZE + column] = (row + column + 1) as i64;
            b[row * SIZE + column] = (row + column + 1) as i64;
        }
    }
    for row in 0..SIZE {
        for column in 0..SIZE {
            let mut value = 0i64;
            for inner in 0..SIZE {
                value += a[row * SIZE + inner] * b[inner * SIZE + column];
            }
            c[row * SIZE + column] = value;
        }
    }
    let total: i64 = c.iter().sum();
    let elapsed_ns = started.elapsed().as_nanos();
    println!("{}", total);
    eprintln!("rust_timer_ns={elapsed_ns}");
}
