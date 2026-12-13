#include <asm-generic/socket.h>
#include <cerrno>
#include <functional>
#include <cstring>
#include <thread>
#include <format>
#include <iostream>
#include <cstddef>
#include <cstdint>
#include <random>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <mutex>
#include <arpa/inet.h>
#include <thread>
#include <sys/epoll.h>
#include <sched.h>
#include <fstream>
#include <string>
#include <string_view>
#include <cstdlib>
#include <algorithm>
#include <vector>

using u32 = uint32_t;
using u64 = uint64_t;
constexpr u64 chief_id = 0;
constexpr uint16_t port_num = 5000;
constexpr u64 max_events = 10000;
constexpr u64 max_conn = 10000;

inline void do_work(const std::vector<uint8_t> &inarr) {

    // One RNG per thread, so there's no locking or sharing between threads
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<int> rounds_dist(50, 500);  // the jitter knob

    const int rounds = rounds_dist(rng);

    // FNV-1a hash over the payload, repeated `rounds` times
    std::uint64_t h = 14695981039346656037ULL;
    for (int r = 0; r < rounds; ++r) {
        for (uint8_t b : inarr) {
            h ^= b;
            h *= 1099511628211ULL;
        }
        h ^= h >> 29;  // extra mixing so rounds depend on each other
    }

    // Stops the compiler from optimizing the whole computation away
    static thread_local volatile std::uint64_t sink;
    sink = h;
    (void) sink;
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

class WorkerData {

    const u64 n_workers;

    // Worker data for each worker.
    std::vector<u64> active_connections;
    std::vector<u64> bytes_processesed;
    std::vector<double> data_rate;
    std::vector<std::mutex> locks;

public:
    WorkerData(const size_t n_workers) :
                n_workers(n_workers),
                active_connections(n_workers),
                bytes_processesed(n_workers),
                data_rate(n_workers),
                locks(n_workers) {}

    void new_connection(u64 for_id) {
        std::lock_guard lg(locks[for_id]);
        active_connections[for_id] += 1;
    }

    void drop_connection(u64 for_id) {
        std::lock_guard lg(locks[for_id]);
        if(active_connections[for_id] > 0) {
            active_connections[for_id] -= 1;
        }
    }

    void update_bytes_processed(u64 for_id, u64 n_bytes_processesed) {
        std::lock_guard lg(locks[for_id]);
        bytes_processesed[for_id] += n_bytes_processesed;
    }

    void chief_collect_data() {

        std::vector<u64>    lac(n_workers); // local active connections
        std::vector<u64>    lbp(n_workers); // local bytes processed
        std::vector<double> ldr(n_workers); // local data rate

        for(u64 worker_id = 0; worker_id < n_workers; ++worker_id) {
            {
                // Lock access for the thread and collect its current data.
                std::lock_guard lg(locks[worker_id]);

                lac[worker_id] = active_connections[worker_id];
                lbp[worker_id] = bytes_processesed[worker_id];
                ldr[worker_id] = data_rate[worker_id];
            }
        }

        // Total active connections is sum of the lac vector.
        // Total bytes processesed is sum of the lbp vector.
        // Data rate is the sum of the ldr vector.
        u64 total_conn = 0;
        u64 total_bytes_processed = 0;
        double total_data_rate = 0;
        for(u64 worker_id = 0; worker_id < n_workers; ++worker_id) {
            total_conn += lac[worker_id];
            total_bytes_processed += lbp[worker_id];
            total_data_rate += ldr[worker_id];
        }

        print_table(lac, lbp, ldr, total_conn, total_bytes_processed, total_data_rate);
    }

private:

    // Number of lines the previous table took up, so the next one can be drawn over it.
    u64 printed_lines = 0;

    // 1536 -> "1.50 KiB"
    static std::string human_bytes(double bytes) {
        static constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
        int unit = 0;
        while(bytes >= 1024.0 && unit < 5) {
            bytes /= 1024.0;
            ++unit;
        }
        return unit == 0 ? std::format("{:.0f} {}", bytes, units[unit])
                         : std::format("{:.2f} {}", bytes, units[unit]);
    }

    // Draws the table, overwriting the previous one in place when stdout is a terminal.
    // Only the chief calls this, so printed_lines needs no lock.
    void print_table(const std::vector<u64> &lac, const std::vector<u64> &lbp,
                     const std::vector<double> &ldr, u64 total_conn,
                     u64 total_bytes_processed, double total_data_rate) {

        // Whether stdout is a terminal; if not (piped to a file), append plain frames instead.
        static const bool is_tty = isatty(STDOUT_FILENO);

        constexpr std::string_view top = "┌────────┬─────────────┬──────────────┬────────────────┐\n";
        constexpr std::string_view sep = "├────────┼─────────────┼──────────────┼────────────────┤\n";
        constexpr std::string_view bot = "└────────┴─────────────┴──────────────┴────────────────┘\n";

        // \x1b[2K clears the line, so a shorter value never leaves old characters behind.
        const std::string_view clear = is_tty ? "\x1b[2K" : "";

        auto row = [&](std::string_view worker, u64 conn, double bytes, double rate) {
            return std::format("{}│ {:>6} │ {:>11} │ {:>12} │ {:>14} │\n", clear, worker, conn,
                               human_bytes(bytes), human_bytes(rate) + "/s");
        };

        std::string frame;

        // Move the cursor back up to the first line of the previous table.
        if(is_tty && printed_lines > 0) {
            frame += std::format("\x1b[{}F", printed_lines);
        }

        frame += std::format("{}papas · {} workers · port {}\n", clear, n_workers, port_num);
        frame += std::format("{}{}", clear, top);
        frame += std::format("{}│ {:>6} │ {:>11} │ {:>12} │ {:>14} │\n", clear,
                             "worker", "connections", "processed", "rate");
        frame += std::format("{}{}", clear, sep);
        for(u64 worker_id = 0; worker_id < n_workers; ++worker_id) {
            frame += row(std::to_string(worker_id), lac[worker_id],
                         static_cast<double>(lbp[worker_id]), ldr[worker_id]);
        }
        frame += std::format("{}{}", clear, sep);
        frame += row("total", total_conn, static_cast<double>(total_bytes_processed), total_data_rate);
        frame += std::format("{}{}", clear, bot);

        // Header line + top + column names + sep + workers + sep + total + bottom.
        printed_lines = n_workers + 7;

        // One write per frame, so the table never shows half-drawn.
        std::cout << frame << std::flush;
    }
};

void server_worker(const u64 worker_id, WorkerData &wd) {

    // Print "[worker N] <what> failed: <strerror> (errno N)" as a single write,
    // so lines from different worker threads don't interleave.
    // errno is captured first, before anything else can overwrite it.
    auto log_err = [worker_id](std::string_view what) {
        const int err = errno;
        std::cerr << std::format("[worker {}] {} failed: {} (errno {})\n",
                                 worker_id, what, std::strerror(err), err);
    };

    // Chief will collect information about all the other threads.
    bool is_chief = worker_id == chief_id;
    if(is_chief) {
        std::cout << std::format("[chief] up and running.\n");
    }

    // Create socket, set socket options for address and port reuse between workers.
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if(server_fd < 0) {
        log_err("socket()");
        return;
    }
    int opt = 1;
    if(setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        log_err("setsockopt(SO_REUSEADDR)");
        close(server_fd);
        return;
    }
    if(setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) {
        log_err("setsockopt(SO_REUSEPORT)");
        close(server_fd);
        return;
    }

    // Bind to shared IP and port.
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_num);

    if(bind(server_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        log_err(std::format("bind(0.0.0.0:{})", port_num));
        close(server_fd);
        return;
    }

    // Listen on the kernel managed worker accept queue.
    if(listen(server_fd, max_conn) < 0) {
        log_err("listen()");
        close(server_fd);
        return;
    }

    // Worker started.
    int epoll_fd = epoll_create1(0);
    if(epoll_fd == -1) {
        log_err("epoll_create1()");
        close(server_fd);
        return;
    }

    // Register listening socket with epoll
    struct epoll_event event;
    event.events = EPOLLIN;
    event.data.fd = server_fd;

    if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_fd, &event) == -1) {
        log_err("epoll_ctl(ADD listen socket)");
        close(epoll_fd);
        close(server_fd);
        return;
    }

    struct epoll_event events[max_events];

    // std::size_t total_bytes_processed = 0;
    // using clock = std::chrono::steady_clock;
    // auto last_report = clock::now();
    // constexpr auto report_interval = std::chrono::milliseconds{250};

    int timeout = is_chief ? 100 : -1;

    for(;;) {

        int n = epoll_wait(epoll_fd, events, max_events, timeout);

        if(n < 0) {
            // EINTR just means a signal arrived; anything else is unexpected.
            if(errno != EINTR) {
                log_err("epoll_wait()");
            }
            continue;
        }

        if(n > 0) {
            // Process events...
            for(int i = 0; i < n; ++i) {
                int fd = events[i].data.fd;
                if (fd == server_fd) {
                    int client_fd = accept4(server_fd, nullptr, nullptr, SOCK_NONBLOCK);
                    if(client_fd < 0) {
                        // EAGAIN: no pending connection. ECONNABORTED: client gave up. Both are normal.
                        if(errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
                            log_err("accept4()");
                        }
                        continue;
                    }

                    struct epoll_event client_event;
                    client_event.events = EPOLLIN;
                    client_event.data.fd = client_fd;
    
                    if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &client_event) == -1) {
                        log_err(std::format("epoll_ctl(ADD client fd {})", client_fd));
                        close(client_fd);
                        continue;
                    }

                    // New connection is now established.
                    wd.new_connection(worker_id);
                }

                else {
                    // Client event.
                    int client_fd = fd;
                    std::vector<uint8_t> incoming(512);
                    ssize_t read_status = read(client_fd, incoming.data(), incoming.size());
                    if(read_status < 0) {
                        if(errno != EAGAIN && errno != EWOULDBLOCK) {
                            // ECONNRESET is a client dropping the connection, so don't report it.
                            if(errno != ECONNRESET) {
                                log_err(std::format("read(client fd {})", client_fd));
                            }
                            epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client_fd, nullptr);
                            close(client_fd);
                        }
                    } else if(read_status == 0) {

                        // Delete a registered client.
                        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client_fd, nullptr);
                        close(client_fd);
                        wd.drop_connection(worker_id);
                    } else {

                        // Received data, run the computation.
                        incoming.resize(read_status);
                        do_work(incoming);
                        wd.update_bytes_processed(worker_id, incoming.size());
                    }
                }
            }
        }

        wd.chief_collect_data();
    }

}

int main() {

    const size_t n_workers = worker_count();

    std::cout << std::format("starting papas server with {} workers ...\n", n_workers);

    // Create the workers.
    std::vector<std::thread> workers;
    WorkerData wd(n_workers);
    workers.reserve(n_workers);
    for(unsigned i = 0; i < n_workers; ++i) {
        workers.emplace_back(server_worker, i, std::ref(wd));
    }

    // Wait for workers to exit.
    for(auto& t : workers) {
        t.join();
    }
}
