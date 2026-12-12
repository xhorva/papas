#include <format>
#include <thread>
#include <iostream>
#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <chrono>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <thread>
#include <utility>
#include <queue>
#include <future>
#include <sys/epoll.h>
#include <sched.h>
#include <fstream>
#include <string>
#include <cstdlib>
#include <algorithm>

typedef uint32_t u32;
typedef uint64_t u64;
constexpr uint16_t port_num = 5000;
constexpr u64 max_events = 32;

class ConnQueue {
    std::mutex m_;
    std::condition_variable cv_;
    std::queue<int> q_;
public:
    void push(int fd) {
        { std::lock_guard lk(m_); q_.push(std::move(fd)); }
        cv_.notify_one();
    }

    int pop() {
        std::unique_lock lk(m_);
        cv_.wait(lk, [&]{ return !q_.empty(); });
        int s = std::move(q_.front());
        q_.pop();
        return s;
    }
};

class ResultQueue {
    std::mutex m_;
    std::queue<size_t> q_;
public:
    
    // called by workers, push n bytes processed
    void push(size_t bp) {
        std::lock_guard lk(m_);
        q_.push(std::move(bp));
    }

    // 
    size_t try_all_pop() {
        std::lock_guard lk(m_);
        size_t collected = 0;
        while(!q_.empty()) {
            auto q_value = std::move(q_.front());
            q_.pop();
            collected += q_value;
        }
        return collected;
    }
};

inline void do_work(const std::array<std::byte, 64> &inarr) {
    // One RNG per thread, so there's no locking or sharing between threads
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<int> rounds_dist(50, 500);  // the jitter knob

    const int rounds = rounds_dist(rng);

    // FNV-1a hash over the payload, repeated `rounds` times
    std::uint64_t h = 14695981039346656037ULL;
    for (int r = 0; r < rounds; ++r) {
        for (std::byte b : inarr) {
            h ^= std::to_integer<std::uint8_t>(b);
            h *= 1099511628211ULL;
        }
        h ^= h >> 29;  // extra mixing so rounds depend on each other
    }

    // Stops the compiler from optimizing the whole computation away
    static thread_local volatile std::uint64_t sink;
    sink = h; 
}

size_t handle_client(const int fd, ResultQueue& rq) {
    // wait for data
    constexpr std::size_t rx_buf_sz = 64;
    std::array<std::byte, rx_buf_sz> rx_buf{};

    std::size_t bytes_processed = 0;

    while(true) {
        auto bytes_received = recv(fd, rx_buf.data(), rx_buf_sz, 0);
        // connection teardown
        if(bytes_received <= 0) {
            break;
        }
        do_work(rx_buf);
        bytes_processed += bytes_received;
        if(bytes_processed > 100000) {
            rq.push(bytes_processed);
            bytes_processed = 0;
        }
    }
    close(fd);

    return bytes_processed;
}


// Number of CPUs this process may actually use:
//   min(CPUs in our affinity mask, cgroup v2 CPU quota), never less than 1.
// - affinity covers taskset / cpusets / docker --cpuset-cpus
// - cpu.max covers docker --cpus / Kubernetes CPU limits (nproc ignores these)
size_t effective_cpus() {
    size_t n = std::max(1u, std::thread::hardware_concurrency());

    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        n = std::max(1, CPU_COUNT(&set));
    }

    // cgroup v2: "<quota> <period>" or "max <period>"
    std::ifstream f("/sys/fs/cgroup/cpu.max");
    std::string quota;
    long long period = 0;
    if (f >> quota >> period && quota != "max" && period > 0) {
        long long q = std::stoll(quota);
        size_t limit = static_cast<size_t>(std::max(1LL, (q + period - 1) / period)); // round up
        n = std::min(n, limit);
    }
    return n;
}

// PAPAS_THREADS=<n> overrides the automatic choice.
size_t worker_count() {
    if (const char* env = std::getenv("PAPAS_THREADS")) {
        try {
            long v = std::stol(env);
            if (v > 0) return static_cast<size_t>(v);
        } catch (...) {}
        std::cerr << std::format("ignoring invalid PAPAS_THREADS='{}'\n", env);
    }
    return effective_cpus();
}

void server(void) {
    // n-threads can handle up to n concurrent connections.
    // do_work() is CPU-bound, so one worker per usable CPU.
    const size_t a = worker_count();

    ConnQueue conn_queue;
    ResultQueue result_queue;

    std::vector<std::thread> workers;
    for(size_t i = 0; i < a; ++i) {
        workers.emplace_back([&]{
            for (;;) {
                auto bytes_processed = handle_client(conn_queue.pop(), result_queue);
            }
        });
    }

    std::cout << std::format("starting papas server with {} threads ...\n", a);

    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr {};

    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_num);

    ::bind(sock_fd, (sockaddr*)&addr, sizeof(addr));
    ::listen(sock_fd, SOMAXCONN);

    int epoll_fd = epoll_create1(0);
    if(epoll_fd == -1) {
        close(sock_fd);
        exit(1);
    }

    // Register listening socket with epoll
    struct epoll_event event;
    event.events = EPOLLIN;
    event.data.fd = sock_fd;

    if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sock_fd, &event) == -1) {
        close(epoll_fd);
        close(sock_fd);
        exit(1);
    }

    std::cout << std::format("listening on port {} ...\n", port_num);

    struct epoll_event events[max_events];

    std::size_t total_bytes_processed = 0;

    using clock = std::chrono::steady_clock;
    auto last_report = clock::now();
    constexpr auto report_interval = std::chrono::milliseconds{250};

    // hello-welcome! loop
    for(;;) {
        int n = epoll_wait(epoll_fd, events, max_events, 250);

        if(n > 0) {
            // Process events...
            for(int i = 0; i < n; ++i) {
                int fd = events[i].data.fd;
                if (fd == sock_fd) {
                    int client_fd = ::accept(sock_fd, NULL, NULL);
                    conn_queue.push(client_fd);
                }
            }
        }


        /*
        auto now = clock::now();
        if (now - last_report >= report_interval) {
            auto newly_processed = result_queue.try_all_pop();
            total_bytes_processed += newly_processed;
            std::cout << std::format("\rtotal processed: {} bytes. rate {} Mbit/s", total_bytes_processed, newly_processed * 8 * 4)
                    << std::flush;
            last_report = now;
        }

*/

        auto now = clock::now();
        auto dt = std::chrono::duration<double>(now - last_report).count();
        if (dt >= std::chrono::duration<double>(report_interval).count()) {
            auto newly_processed = result_queue.try_all_pop();
            total_bytes_processed += newly_processed;
            double mbit_s = (static_cast<double>(newly_processed) * 8.0) / dt / 1e6;
            std::cout << std::format("\rtotal processed: {} bytes. rate {:.2f} Mbit/s",
                                     total_bytes_processed, mbit_s)
                      << std::flush;
            last_report = now;
        }
    }

    
}

void client(void) {
    std::cout << "starting papas client ..." << std::endl;

    using namespace std::chrono_literals;

    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in server {};

    server.sin_family = AF_INET;
    server.sin_port   = htons(port_num);
    inet_pton(AF_INET, "34.154.218.187", &server.sin_addr);

    connect(sock_fd, (sockaddr*)&server, sizeof(server));

    constexpr std::size_t tx_buf_sz = 64;
    std::array<std::byte, tx_buf_sz> tx_buf{};
    u32 tx_idx = 0;
    while(1) {

        tx_buf[tx_idx] = static_cast<std::byte>(
            std::to_integer<unsigned int>(tx_buf[tx_idx]) + 1
        );

        if(tx_buf[tx_idx] == std::byte{ 255 }) {
            tx_idx = (tx_idx + 1) % tx_buf_sz;
        }
        send(sock_fd, tx_buf.data(), tx_buf_sz, 0);
        // std::this_thread::sleep_for(1ms);
    }
}

void command_error(void) {
    std::cerr << "command err" << std::endl;
    std::cerr << "select client (1) or server (2)" << std::endl;
}

int main(int argc, char ** argv) {


    bool run_server = false;
    if(argc < 2) {
        command_error();
        exit(1);
    }

    int arg = std::stoi(argv[1]);
    if(arg != 1 && arg != 2) {
        command_error();
        exit(1);
    }

    if(arg == 1) {
        server();
    } else {
        client();
    }

    exit(0);
}
