#pragma once

#include "ledgerline/config.hpp"
#include "ledgerline/gateway.hpp"

#include <memory>
#include <string>

namespace ledgerline {

class GatewayServer {
public:
    explicit GatewayServer(BookConfig config);
    ~GatewayServer();

    GatewayServer(const GatewayServer&) = delete;
    GatewayServer& operator=(const GatewayServer&) = delete;

    // `address` is host:port. A port of 0 asks the OS for one. Returns the
    // bound port, or 0 if the server did not start.
    int listen(const std::string& address);
    void shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ledgerline
