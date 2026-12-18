fn run_matrix(n: i64) -> i64 {
    let mut total: i64 = 0;
    for i in 0..n {
        for j in 0..n {
            for k in 0..n {
                total += i * k + k * j;
            }
        }
    }
    total
}

fn main() {
    let res = run_matrix(200);
    println!("{}", res);
}
