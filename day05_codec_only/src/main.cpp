#include "gateway.hpp"
#include "gateway_config.hpp"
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

// Day 5: report the effective configuration once, before any worker starts.
void log_configuration() {
    const auto& config=payment_gateway::gateway_config();
    for(const auto& warning:config.warnings) payment_gateway::log("config warning: "+warning);
    payment_gateway::log(std::string("config: database=")+(config.database_path?*config.database_path:"(none)")+
        " upstream_timeout_ms="+std::to_string(config.upstream_timeout.count())+
        " db_busy_timeout_ms="+std::to_string(config.database_busy_timeout.count())+
        " max_queued_bytes="+std::to_string(config.max_queued_bytes));
}

// Creates the tables, the authorized merchants and WAL mode if they are
// missing (idempotent: existing rows are kept). Failing here does not stop
// the gateway: every worker retries its own connection, and until the
// database works, merchant checks fail closed with DE39 96.
void prepare_database() {
    const auto& config=payment_gateway::gateway_config();
    if(!config.database_path) {
        payment_gateway::log("no ISO8583_DB_PATH: merchants cannot be verified, 0100/0200 requests will be declined with 96");
        return;
    }
    try {
        payment_gateway::TransactionStore::initialize(*config.database_path,config.database_busy_timeout);
        payment_gateway::log("database ready");
    }
    catch(const std::exception& error) {
        payment_gateway::log(std::string("database not ready (")+error.what()+"); merchant checks fail closed until it is");
    }
}
}
int main(int argc,char* argv[]) {
    if(argc!=3) { std::cerr << "Usage: gateway LISTEN_IPV4:PORT AUTHORIZER_IPV4:PORT\n"; return 2; }
    try {
        const auto listen_address=parse_endpoint(argv[1]);
        const auto authorizer_address=parse_endpoint(argv[2]);
        log_configuration();
        prepare_database();
        payment_gateway::Gateway gateway(listen_address,authorizer_address);
        gateway.run();
    }
    catch(const std::exception& error) {std::cerr << "gateway: " << error.what() << '\n';return 1;}
}
