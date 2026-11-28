// tokio idle probe: a multi-threaded runtime (mio, EPOLLIN|EPOLLOUT|EPOLLRDHUP|EPOLLET
// registrations) holding a connected AF_UNIX stream pair and a TCP loopback
// connection, with readers parked on both. Idle CPU must stay near zero (Brook
// used to re-report EPOLLOUT forever: 100% of a core), and data must still wake
// the readers. Prints TOKIO_IDLE lines, TOKIO_IDLE_OK or TOKIO_IDLE_FAIL, then TOKIO_DONE.
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};

// Worker park/unpark cycles: each spurious epoll report is one more cycle.
// (getrusage(RUSAGE_SELF) on Brook counts only the calling thread.)
fn parks() -> u64 {
    let m = tokio::runtime::Handle::current().metrics();
    (0..m.num_workers()).map(|w| m.worker_park_count(w)).sum()
}

fn cpu_seconds() -> f64 {
    let mut ru: libc::rusage = unsafe { std::mem::zeroed() };
    unsafe { libc::getrusage(libc::RUSAGE_SELF, &mut ru) };
    let t = |v: libc::timeval| v.tv_sec as f64 + v.tv_usec as f64 / 1e6;
    t(ru.ru_utime) + t(ru.ru_stime)
}

fn main() {
    let ok = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime")
        .block_on(run());
    println!("{}", if ok { "TOKIO_IDLE_OK" } else { "TOKIO_IDLE_FAIL" });
    println!("TOKIO_DONE");
}

async fn run() -> bool {
    let (mut a, mut b) = tokio::net::UnixStream::pair().expect("pair");
    let unix_reader = tokio::spawn(async move {
        let mut buf = [0u8; 16];
        let n = b.read(&mut buf).await.unwrap_or(0);
        n
    });
    let tcp = async {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.ok()?;
        let addr = listener.local_addr().ok()?;
        let client = tokio::net::TcpStream::connect(addr).await.ok()?;
        let (server, _) = listener.accept().await.ok()?;
        Some((client, server))
    };
    let tcp = tokio::time::timeout(Duration::from_secs(5), tcp).await.ok().flatten();
    println!("TOKIO_IDLE tcp_loopback={}", tcp.is_some());
    let (tcp_reader, mut tcp_server) = match tcp {
        Some((mut client, server)) => (
            Some(tokio::spawn(async move {
                let mut buf = [0u8; 16];
                client.read(&mut buf).await.unwrap_or(0)
            })),
            Some(server),
        ),
        None => (None, None),
    };
    tokio::time::sleep(Duration::from_millis(200)).await;
    let cpu0 = cpu_seconds();
    let parks0 = parks();
    let t0 = Instant::now();
    tokio::time::sleep(Duration::from_secs(3)).await;
    let cpu = cpu_seconds() - cpu0;
    let idle_parks = parks() - parks0;
    let wall = t0.elapsed().as_secs_f64();
    let pct = 100.0 * cpu / wall;
    println!("TOKIO_IDLE cpu={:.3}s wall={:.3}s cpu_pct={:.1} idle_parks={}", cpu, wall, pct, idle_parks);
    a.write_all(b"ping").await.expect("unix write");
    let unix_n = tokio::time::timeout(Duration::from_secs(2), unix_reader).await;
    let unix_ok = matches!(unix_n, Ok(Ok(4)));
    let mut tcp_ok = true;
    if let (Some(reader), Some(server)) = (tcp_reader, tcp_server.as_mut()) {
        server.write_all(b"pong!").await.expect("tcp write");
        tcp_ok = matches!(tokio::time::timeout(Duration::from_secs(2), reader).await, Ok(Ok(5)));
    }
    println!("TOKIO_IDLE unix_wake={} tcp_wake={}", unix_ok, tcp_ok);
    pct < 10.0 && idle_parks < 100 && unix_ok && tcp_ok
}
