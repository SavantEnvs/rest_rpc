// Fuzz the rest_rpc SERVER side of a connection: the fuzz input is the raw byte stream a peer
// sends over TCP. It is fed to rest_rpc::rpc_connection::start() (what rpc_server spawns for every
// accepted socket), which parses the 32-byte rest_rpc_header (magic, msg_type, function_id,
// body_len), reads the body, and dispatches it through rpc_router::route() -> rpc_codec::unpack
// (from_chars for scalars, raw strings, ylt struct_pack for structs/tuples) into the handlers
// registered below, then writes the response back.
//
// Everything runs on one io_context in this thread over a real loopback TCP pair (the connection
// class only takes an asio::ip::tcp::socket). Per input: connect a fresh socket pair, write the
// input and half-close, drain whatever the server answers, and run until the connection coroutine
// ends. State kept across inputs, on purpose: the io_context, the listening acceptor and the router
// with its handler table (read-only after LLVMFuzzerInitialize); handlers are pure functions. The
// connection, both sockets and the body buffer are new per input.
#include <rest_rpc/rpc_connection.hpp>
#include <rest_rpc/rpc_router.hpp>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace rest_rpc;

namespace {
struct person {
  size_t id;
  std::string name;
  size_t age;
  std::vector<int> scores;
};

// Handler arithmetic wraps in unsigned: the router hands these fuzzer-chosen ints, and a signed
// overflow here would be a harness bug, not a rest_rpc one.
int add(int a, int b) { return (int)((unsigned)a + (unsigned)b); }
int round1(int i) { return i; }
double half(double d) { return d / 2; }
std::string echo(std::string s) { return s; }
std::string_view echo_sv(std::string_view s) { return s; }
person get_person(person p) { return p; }
person modify_person(person p, std::string name) {
  p.name = std::move(name);
  return p;
}
std::vector<std::string> split_list(std::vector<std::string> v, int n) {
  if (n >= 0 && (size_t)n < v.size())
    v.resize((size_t)n);
  return v;
}
void no_arg() {}
asio::awaitable<int> add_coro(int a, int b) { co_return (int)((unsigned)a + (unsigned)b); }
asio::awaitable<std::string> echo_coro(std::string s) { co_return s; }
struct dummy {
  int mul(int a, int b) { return (int)((unsigned)a * (unsigned)b); }
  std::string concat(std::string a, std::string b) { return a + b; }
};
dummy g_dummy;

asio::io_context *g_io;
asio::ip::tcp::acceptor *g_acceptor;
rpc_router *g_router;
bool g_cross_ending = false;

asio::awaitable<void> write_input(tcp_socket &peer, std::string_view in) {
  auto [ec, n] = co_await asio::async_write(peer, asio::buffer(in.data(), in.size()),
                                            asio::as_tuple(asio::use_awaitable));
  (void)n;
  if (!ec) {
    std::error_code ignore;
    peer.shutdown(asio::socket_base::shutdown_send, ignore);
  }
}

asio::awaitable<void> drain(tcp_socket &peer) {
  char buf[4096];
  while (true) {
    auto [ec, n] = co_await peer.async_read_some(asio::buffer(buf),
                                                 asio::as_tuple(asio::use_awaitable));
    (void)n;
    if (ec)
      co_return;
  }
}

asio::awaitable<void> serve(std::shared_ptr<rpc_connection> conn, tcp_socket &peer) {
  co_await conn->start();
  // The connection coroutine has finished with this input; stop the peer side too.
  std::error_code ignore;
  peer.close(ignore);
}
} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  g_io = new asio::io_context(1);
  g_acceptor = new asio::ip::tcp::acceptor(
      *g_io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
  g_router = new rpc_router();
  g_router->register_handler<add>();
  g_router->register_handler<round1>();
  g_router->register_handler<half>();
  g_router->register_handler<echo>();
  g_router->register_handler<echo_sv>();
  g_router->register_handler<get_person>();
  g_router->register_handler<modify_person>();
  g_router->register_handler<split_list>();
  g_router->register_handler<no_arg>();
  g_router->register_handler<add_coro>();
  g_router->register_handler<echo_coro>();
  g_router->register_handler<&dummy::mul>(&g_dummy);
  g_router->register_handler<&dummy::concat>(&g_dummy);
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  tcp_socket peer(*g_io);
  tcp_socket server_side(*g_io);
  peer.connect(g_acceptor->local_endpoint());
  g_acceptor->accept(server_side);

  auto conn = std::make_shared<rpc_connection>(std::move(server_side), 0, *g_router,
                                               g_cross_ending);
  std::string_view in(reinterpret_cast<const char *>(data), size);
  asio::co_spawn(*g_io, write_input(peer, in), asio::detached);
  asio::co_spawn(*g_io, drain(peer), asio::detached);
  asio::co_spawn(*g_io, serve(conn, peer), asio::detached);
  g_io->restart();
  g_io->run();

  conn->close(false);
  g_io->restart();
  g_io->run();
  // rpc_connection::start() stores the connection in a thread_local context; drop it.
  get_context().set_connection(nullptr);
  get_context().set_delay(false);
  return 0;
}
