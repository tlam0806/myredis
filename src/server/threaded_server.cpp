#include "server/threaded_server.hpp"

namespace myredis {

ThreadedServer::ThreadedServer(std::uint16_t port, std::size_t shard_count,
                               std::size_t client_thread_count, const std::string& address)
{
    shards_.resize(shard_count);
    std::vector<Shard*> raw_shards;
    raw_shards.reserve(shard_count);
    for (std::size_t i = 0; i < shard_count; ++i) {
        shards_[i] = std::make_unique<Shard>(client_thread_count);
        raw_shards.emplace_back(shards_[i].get());
    }
    clients_.resize(client_thread_count);
    std::vector<ClientThread*> raw_clients;
    raw_clients.reserve(client_thread_count);
    for (std::size_t i = 0; i < client_thread_count; ++i) {
        clients_[i] = std::make_unique<ClientThread>(i, raw_shards);
        raw_clients.push_back(clients_[i].get());
        for (auto shard : raw_shards) {
            shard->lane(i).on_reply = [client = clients_[i].get()] () {
                client->wake();
            };
        }
    }
    acceptor_ = std::make_unique<Acceptor>(port, raw_clients, address);
}

ThreadedServer::~ThreadedServer() {
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        clients_[i]->stop();
    }
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        shards_[i]->stop();
    }
    for (std::thread& thread : threads_) {
        thread.join();
    }
}

std::uint16_t ThreadedServer::port() const {
    return acceptor_->port();
}

void ThreadedServer::run() {
    threads_.reserve(shards_.size() + clients_.size());
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        threads_.emplace_back([shard = shards_[i].get()] {
            shard->run();
        });
    }
    for (std::size_t i = 0; i < clients_.size(); ++i) {
        threads_.emplace_back([client = clients_[i].get()] {
            client->run();
        });
    }
    acceptor_->run();
}

void ThreadedServer::stop() {
    acceptor_->stop();
}

}  // namespace myredis
