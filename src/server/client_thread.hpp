#pragma once

#include <atomic>
#include <cstddef>
#include <string_view>
#include <vector>
#include <sys/socket.h>
#include <unordered_map>
#include <unistd.h>
#include <cerrno>

#include "net/poller.hpp"
#include "server/shard.hpp"
#include "util/spsc_queue.hpp"
#include "server/reorder_buffer.hpp"

namespace myredis {

// Which of `shard_count` shards owns `key`. Every client thread must agree,
// so the same key always reaches the same shard.
std::size_t shard_of(std::string_view key, std::size_t shard_count);

// The reply to a command whose keys are on different shards (multi-key DEL
// or EXISTS). Same wording as Redis Cluster, with "shard" for "slot".
inline constexpr std::string_view kCrossShardError =
    "-CROSSSLOT Keys in request don't hash to the same shard\r\n";

// Phase 3, step 2: one client thread. It owns some client connections and
// talks to every shard; it never touches a Store.
//
// For each of its connections it:
//  - reads the socket (level-triggered read, like Server::on_readable) and
//    parses complete commands from the connection's input;
//  - gives each command the connection's next sequence number and sends it,
//    as a Request that owns its bytes, to the shard that owns its key, on
//    lane `index` of that shard. Notifying takes the shard's lock, so each
//    shard that got commands is notified once, after the whole input is
//    dispatched, not once per command;
//  - collects the replies from its lane of every shard, and writes them to
//    the socket in sequence order, whatever order the shards answered in.
//
// Contract (what the tests check): a connection's output is byte for byte what
// handle_input (server/handler.hpp) would produce for its input against one
// Store, except:
//  - a DEL or EXISTS whose keys are on more than one shard gets
//    kCrossShardError instead (not run at all);
//  - two connections touching the same keys may interleave differently.
// Also:
//  - a protocol error: answer every command before it, then the error reply
//    (as handle_input writes it), then close the connection;
//  - the client closes its side (read() returns 0): answer every command it
//    sent, then close;
//  - a connection that goes away with commands still at the shards must not
//    see, nor give to a later connection with the same fd, their replies;
//  - a command with no key (e.g. PING) may be answered right here, but its
//    reply still goes out in sequence order.
//
// Limits: a connection has at most kMaxInFlight commands at the shards or
// waiting to be written in order; past that, stop parsing it until replies
// come back. A request queue can be full too: same thing.
//
// Waking up: run() sleeps in its poller. It must wake when a socket is ready,
// when a shard has pushed replies to its lane (the shard calls wake()), when
// add_connection() hands it a socket, and when stop() is called.
class ClientThread {
public:
    static constexpr std::size_t kMaxInFlight = 1024;
    static constexpr std::size_t kNewConnectionCapacity = 256;

    // `index`: this thread's lane in every shard. `shards`: all the shards, in
    // shard order; each must have a lane for this thread. They must outlive
    // this object.
    ClientThread(std::size_t index, std::vector<Shard*> shards);
    // Closes the connections still open.
    ~ClientThread();
    ClientThread(const ClientThread&) = delete;
    ClientThread& operator=(const ClientThread&) = delete;

    // The acceptor thread (one thread only): hand over a connected,
    // non-blocking socket, which this thread now owns. Returns false, and
    // leaves the socket to the caller, if too many are waiting already.
    bool add_connection(int fd);

    // Any thread: wake run() up. Shards call it after pushing replies.
    void wake();

    // This thread's loop, until stop().
    void run();

    // Any thread: make run() return.
    void stop();

private:
    struct Connection {
        std::string in;    // received, not yet parsed
        std::string out;   // replies in order, not yet written
        ReorderBuffer replies{kMaxInFlight};
        bool stop_read = false;
        bool stop_write = false;
        bool visit_marked = false;  // its fd is in to_visit_
    };

    void read_socket(int fd, Connection& c);
    void write_socket(int fd, Connection& c);

    // Only these two set stop_read and stop_write, so that the flags and the
    // poller always change together. Calling them again does nothing.
    //
    // The client sends no more (or sent garbage), but still gets its replies.
    void stop_reading(int fd, Connection& c);
    // The socket failed: no more reads or writes. The fd stays open until the
    // commands in flight are answered, so the kernel can't reuse its number.
    void mark_broken(int fd, Connection& c);

    void close_conn(int fd);

    // Sends the complete commands in c.in to the shards, removes them from c.in,
    // and notifies the shards that got some.
    void dispatch(int fd, Connection& c);
    // The loop of dispatch(). Returns what is left of c.in, as a view into it:
    // a command counts as consumed only once it is answered or pushed.
    std::string_view dispatch_impl(int fd, Connection& c);

    void drain_replies();

    void close_if_done(int fd, Connection& c);

    void visit_later(int fd, Connection& c);

    std::size_t index_;
    std::vector<Shard*> shards_;
    net::Poller poller_;
    // Sockets from add_connection(), not yet picked up by run().
    SpscQueue<int, kNewConnectionCapacity> new_connections_;
    std::unordered_map<int, Connection> conns_;
    std::atomic<bool> stopping_{false};
    // Connections to dispatch, write and maybe close on the next pass: they got
    // a reply, or have commands that didn't fit.
    std::vector<int> to_visit_;
    std::vector<int> visiting_;  // the ones being visited in this pass
    // By shard: got a command since its last notify(). Sized from shards_, so it
    // must be declared after it.
    std::vector<bool> should_notify_;
    // Arguments of the command being dispatched, valid until the next
    // parse_command(). A member so that its memory is reused.
    std::vector<std::string_view> args_;
};

}  // namespace myredis
