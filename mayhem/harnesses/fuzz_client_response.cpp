// Fuzz the rest_rpc CLIENT side: the fuzz input (after a 1-byte selector) is the raw reply a
// server sends back. rest_rpc::rpc_client connects to an acceptor this harness owns on loopback,
// sends a real call<fn>() request, and then parses whatever comes back in wait_response(): the
// 32-byte rest_rpc_header (magic, msg_type, function_id, body_len), the body (resize(body_len)),
// the leading rpc_errc byte, and rpc_codec::unpack<R>() of the rest (from_chars for scalars, raw
// string, ylt struct_pack for structs/containers). The first input byte picks the call, i.e. the
// return type R the client decodes.
//
// The client runs on rest_rpc's global executor pool (rpc_client always uses it); this thread
// plays the server: accept, write the reply bytes, half-close, and wait for the call to finish.
// rpc_codec::unpack reports undecodable data by throwing std::invalid_argument ("unpack failed")
// out of call(), which is how an application sees it, so that one exception type is caught;
// anything else escapes and crashes. State kept across inputs, on purpose: the global executor
// pool and the listening acceptor. The rpc_client and both sockets are new per input.
#include <rest_rpc/rpc_client.hpp>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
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

// Remote procedures the client calls; only their signatures (name -> function_id, return type)
// matter on the client side.
int add(int a, int b) { return a + b; }
double half(double d) { return d / 2; }
std::string echo(std::string s) { return s; }
person get_person(person p) { return p; }
std::vector<std::string> list_names(int n) { return std::vector<std::string>((size_t)n); }
std::tuple<int, std::string, double> triple() { return {}; }
void no_arg() {}
asio::awaitable<std::string> echo_coro(std::string s) { co_return s; }

asio::io_context *g_io;
asio::ip::tcp::acceptor *g_acceptor;
std::string g_port;

template <typename R> void consume(const call_result<R> &r) {
  volatile auto ec = r.ec;
  (void)ec;
}

asio::awaitable<void> do_call(uint8_t which) {
  rpc_client client;
  auto ec = co_await client.connect("127.0.0.1", g_port);
  if (ec)
    co_return;
  switch (which % 8) {
  case 0: consume(co_await client.call<add>(1, 2)); break;
  case 1: consume(co_await client.call<half>(3.0)); break;
  case 2: consume(co_await client.call<echo>(std::string("hello"))); break;
  case 3: consume(co_await client.call<get_person>(person{1, "tom", 20, {1, 2}})); break;
  case 4: consume(co_await client.call<list_names>(3)); break;
  case 5: consume(co_await client.call<triple>()); break;
  case 6: consume(co_await client.call<no_arg>()); break;
  default: consume(co_await client.call<echo_coro>(std::string("hi"))); break;
  }
  client.close();
}
} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  g_io = new asio::io_context(1);
  g_acceptor = new asio::ip::tcp::acceptor(
      *g_io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
  g_port = std::to_string(g_acceptor->local_endpoint().port());
  (void)get_global_executor();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1)
    return -1;
  auto fut = async_future(get_global_executor(), do_call(data[0]));

  tcp_socket server_side(*g_io);
  g_acceptor->accept(server_side);
  std::error_code ec;
  asio::write(server_side, asio::buffer(data + 1, size - 1), ec);
  server_side.shutdown(asio::socket_base::shutdown_send, ec);

  try {
    fut.get();
  } catch (const std::invalid_argument &) {
    // rpc_codec::unpack: "unpack failed" on a reply that does not decode as R.
  }
  server_side.close(ec);
  return 0;
}
