#include "gateway.hpp"
#include "logger.hpp"
#include "transaction_store.hpp"
#include <boost/asio.hpp>
#include <iostream>
#include <stdexcept>
#include <string>
namespace {
payment_gateway::Gateway::tcp::endpoint parse_endpoint(const std::string& text) {
    const auto colon=text.find(':');
    if(colon==text.npos || text.find(':',colon+1)!=text.npos) throw std::runtime_error("Expected IPv4:port: " + text);
    const auto host=text.substr(0,colon);
    const auto port_text=text.substr(colon+1);
    if(port_text.empty() || port_text.find_first_not_of("0123456789")!=text.npos) throw std::runtime_error("Invalid port: " + port_text);
    unsigned long port=0;
    try { port=std::stoul(port_text); }
    catch(const std::exception&) { throw std::runtime_error("Invalid port: " + port_text); }
    if(port==0 || port>65535) throw std::runtime_error("Port out of range");
    boost::system::error_code error;
    const auto address=boost::asio::ip::make_address_v4(host,error);
    if(error) throw std::runtime_error("Invalid IPv4 address: " + host);
    return {address,static_cast<unsigned short>(port)};
}

// Day 4: prepare the shared database once, before any worker starts. A
// failure here never stops the gateway: it keeps forwarding, and each worker
// retries opening the database when it sees a financial message.
void initialize_persistence() {
    const auto& path = payment_gateway::database_path_from_environment();
    if (!path) {
        payment_gateway::log("Persistence disabled: ISO8583_DB_PATH is not set");
        return;
    }
    try {
        payment_gateway::TransactionStore::initialize(*path);
        payment_gateway::log("Persistence enabled: database " + *path);
    } catch (const std::exception& error) {
        payment_gateway::log(std::string("Persistence: cannot initialize database (") + error.what() +
                             "); forwarding continues");
    }
}
}
int main(int argc,char* argv[]) {
    if(argc!=3) { std::cerr << "Usage: gateway LISTEN_IPV4:PORT AUTHORIZER_IPV4:PORT\n"; return 2; }
    try {
        const auto listen_address=parse_endpoint(argv[1]);
        const auto authorizer_address=parse_endpoint(argv[2]);
        initialize_persistence();
        payment_gateway::Gateway gateway(listen_address,authorizer_address);
        gateway.run();
    }
    catch(const std::exception& error) {std::cerr << "gateway: " << error.what() << '\n';return 1;}
}
