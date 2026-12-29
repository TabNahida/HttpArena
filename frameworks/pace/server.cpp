#include "endpoints.hpp"

#include <pace/gateway/edge.hpp>
#include <pace/quic/listener_group.hpp>
#include <pace/runtime/signal.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/websocket/tunneled.hpp>

#include <sched.h>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace arena {
namespace ws = pace::websocket;

static http::response sum(const http::request& request) {
    auto a = parameter(request.target, "a");
    auto b = parameter(request.target, "b");
    auto c = request.method == "POST" ? integer(request.body) : std::optional<int>(0);
    if (!a || !b || !c) return http::text("Invalid summand", 400);
    return {.body = std::to_string(std::int64_t(*a) + *b + *c), .content_type = "text/plain"};
}

static pace::task<http::response> delay(const http::request& request) {
    auto ms = integer(request.path_param("ms"));
    if (!ms || *ms < 0 || *ms > 60000) co_return http::text("Invalid delay", 400);
    if (*ms != 0) co_await pace::sleep_for(std::chrono::milliseconds(*ms));
    co_return http::response{.body = std::to_string(*ms), .content_type = "text/plain"};
}

static pace::task<void> echo_ws(ws::tunneled_stream& stream) {
    while (auto message = co_await stream.receive())
        co_await stream.send(std::move(*message));
}

static http::handler make_routes() {
    http::router app;
    app.get("/baseline11", sum);
    app.post("/baseline11", sum);
    app.get("/baseline2", sum);
    app.get("/delay/:ms", delay);
    app.post("/echo", [](http::request request) {
        return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"};
    });
    app.get("/ws", ws::accept_handler(echo_ws));
    app.post("/benchmark.BenchmarkService/GetSum", get_sum);
    app.get("/static/*", asset);
    app.add("HEAD", "/static/*", asset);
    add_json_routes(app);
    return app;
}

static pace::task<void> stop_on_signal(pace::runtime& pool, pace::signal_set& signals) {
    co_await signals.wait();
    pool.stop();
}

static pace::task<void> serve_worker(int cpu, pace::quic::listener& udp_listener,
                                     const pace::tls::config& tls, http::handler routes) {
    using namespace pace;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (sched_setaffinity(0, sizeof(mask), &mask) != 0)
        throw std::runtime_error("sched_setaffinity failed");

    auto& io = this_context();
    tcp::listen_options listen{.reuse_port = true, .backlog = 8192};
    tcp::listener plain(io, {"0.0.0.0", 8080}, listen);
    tcp::listener secure(io, {"0.0.0.0", 8081}, listen);
    tcp::listener h2c(io, {"0.0.0.0", 8082}, listen);
    tcp::listener h2(io, {"0.0.0.0", 8443}, listen);

    constexpr std::size_t keep_alive = 10'000'000;
    gateway::gateway_options clear;
    clear.http1.bounds.max_requests_per_connection = keep_alive;
    clear.http2.bounds.max_requests_per_connection = keep_alive;
    auto encrypted = clear;
    encrypted.tls = &tls;
    http3::server_options h3;
    h3.bounds.max_requests_per_connection = keep_alive;
    // Admit the full set of bidirectional streams granted by QUIC.
    h3.bounds.max_concurrent_streams = h3.bounds.max_concurrent_handlers =
        pace::quic::transport_options{}.initial_max_streams_bidi;

    co_await with_task_group([&](task_group& group) -> task<void> {
        (void)group.spawn(gateway::serve_gateway(plain, routes, clear));
        (void)group.spawn(gateway::serve_gateway(secure, routes, encrypted));
        (void)group.spawn(gateway::serve_gateway(h2c, routes, clear));
        (void)group.spawn(gateway::serve_gateway(h2, routes, encrypted));
        (void)group.spawn(http3::serve(udp_listener, routes, h3));
        co_await group.join();
    });
}

void run() {
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0)
        throw std::runtime_error("sched_getaffinity failed");

    pace::tls::config tls;
    tls.identity = pace::crypto::credentials::from_pem_files("/certs/server.crt", "/certs/server.key");
    tls.alpn = {"h2", "http/1.1"};
    auto quic_tls = tls;
    quic_tls.alpn = {"h3"};
    pace::runtime pool(CPU_COUNT(&cpus));
    pace::quic::listener_group quic(pool, {"0.0.0.0", 8443}, quic_tls);
    pace::signal_set signals(pool.context(0), {pace::process_signal::interrupt, pace::process_signal::terminate});
    pool.context(0).spawn(stop_on_signal(pool, signals));

    std::size_t index = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &cpus)) continue;
        pool.context(index).spawn(serve_worker(cpu, quic[index], tls, make_routes()));
        ++index;
    }
    pool.run_on_current_thread();
}
} // namespace arena

int main() {
    try {
        arena::run();
    } catch (const std::exception& e) {
        std::cerr << "PACE: " << e.what() << '\n';
        return 1;
    }
}
