#include "session.hpp"
#include "logger.hpp"
#include "iso8583_parser.hpp"
#include "financial_event.hpp"
#include "transaction_store.hpp"
#include <chrono>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <unistd.h>
namespace payment_gateway {
// Day 4: record one parsed message, best effort. Called by observe_frames()
// on a COPY of the bytes: the original frame is forwarded by the caller
// whatever happens here. Nothing in this function may throw, and the log
// lines never contain field values (no PAN, no raw wire), only the operation,
// the outcome of the database work, and error texts that hold no data.
void Session::persist(const ParsedMessage& message,const char* direction) {
    const auto& path=database_path_from_environment();
    if(!path) return;   // persistence disabled: forward only
    try {
        const auto now=std::chrono::system_clock::now();
        const auto event=map_financial_event(message,now);
        if(!event) return;   // 0800/0810 and other non-financial traffic: no row
        if(!store_) store_=std::make_unique<TransactionStore>(*path);   // this worker's connection
        const RecordResult result=store_->record(*event,now);
        log(std::string(direction)+" "+event->operation+": "+to_string(result));
    } catch(const MappingError& error) {
        log(std::string(direction)+" financial message not recorded: "+error.what());
    } catch(const DatabaseError& error) {
        // Technical failure (locked beyond the busy timeout, I/O, ...). It is
        // not a payment decline: no row is changed, the frame is still
        // forwarded, and the next message tries again.
        log(std::string(direction)+" persistence failed: "+error.what());
    } catch(const std::exception& error) {
        log(std::string(direction)+" persistence failed: "+error.what());
    }
}
void Session::observe_frames(std::string& pending,const char* data,std::size_t size,const char* direction) {
    constexpr std::size_t header_size=2;
    constexpr std::size_t max_frame_size=65535;
    pending.append(data,size);
    static const Iso8583Parser parser{};
    while(pending.size()>=header_size) {
        const auto b0=static_cast<unsigned char>(pending[0]);
        const auto b1=static_cast<unsigned char>(pending[1]);
        const std::size_t length=(static_cast<std::size_t>(b0)<<8U)|b1;
        if(length==0 || length>max_frame_size){log(std::string(direction)+" invalid frame length");pending.clear();return;}
        if(pending.size()-header_size<length)return;
        const std::string payload=pending.substr(header_size,length);
        try {
            const auto message=parser.parse(payload);
            const auto count=std::count(message.present.begin(),message.present.end(),true);
            log(std::string(direction)+" ISO8583 MTI="+message.mti+" fields="+std::to_string(count));
            // Day 4: runs before the frame is forwarded, so a request's PENDING
            // row exists before the authorizer can answer it, even when the
            // answer comes back through another connection.
            persist(message,direction);
        } catch(const ParseError& error) {log(std::string(direction)+" unparsed ISO8583 frame: "+error.what());}
        pending.erase(0,header_size+length);
    }
}
Session::Session(asio::io_context& io,tcp::endpoint destination)
    : client_(io),authorizer_(io),destination_(destination) {}
tcp::socket& Session::client(){return client_;}
void Session::start() {
    boost::system::error_code error;
    authorizer_.connect(destination_,error);
    if(error){log("Authorizer connection failed: "+error.message());stop();return;}
    read_client();read_authorizer();
}
void Session::read_client() {
    auto self=shared_from_this();
    client_.async_read_some(asio::buffer(to_authorizer_),[self](const boost::system::error_code& error,std::size_t bytes){
        if(self->stopped_)return;
        if(error==asio::error::eof){self->client_eof_=true;self->half_close(self->authorizer_);self->finish_if_done();}
        else if(error){self->stop();}
        else {
            self->observe_frames(self->pending_requests_,self->to_authorizer_.data(),bytes,"request");
            asio::async_write(self->authorizer_,asio::buffer(self->to_authorizer_.data(),bytes),[self](const boost::system::error_code& write_error,std::size_t){
                if(write_error)self->stop();
                else if(!self->stopped_)self->read_client();
            });
        }
    });
}
void Session::read_authorizer() {
    auto self=shared_from_this();
    authorizer_.async_read_some(asio::buffer(to_client_),[self](const boost::system::error_code& error,std::size_t bytes){
        if(self->stopped_)return;
        if(error==asio::error::eof){self->authorizer_eof_=true;self->half_close(self->client_);self->finish_if_done();}
        else if(error){self->stop();}
        else {
            // Day 4: a response is forwarded FIRST and observed after the write
            // completes, so a slow or locked database never delays the reply to
            // the client. (Requests are the opposite: they are observed before
            // forwarding, so their PENDING row exists before any answer.)
            // to_client_ still holds these bytes here: the next read starts
            // only after this handler.
            asio::async_write(self->client_,asio::buffer(self->to_client_.data(),bytes),[self,bytes](const boost::system::error_code& write_error,std::size_t){
                // The authorizer's outcome is real even if the client is gone.
                self->observe_frames(self->pending_responses_,self->to_client_.data(),bytes,"response");
                if(write_error)self->stop();
                else if(!self->stopped_)self->read_authorizer();
            });
        }
    });
}
void Session::half_close(tcp::socket& socket) {
    boost::system::error_code ignored;
    socket.shutdown(tcp::socket::shutdown_send,ignored);
}
void Session::finish_if_done(){if(client_eof_ && authorizer_eof_)stop();}
void Session::stop(){
    if(stopped_)return;
    stopped_=true;
    boost::system::error_code ignored;
    client_.close(ignored);
    authorizer_.close(ignored);
}
void serve_client(tcp::socket::native_handle_type fd,tcp::endpoint destination){
    try {
        asio::io_context io;
        auto session=std::make_shared<Session>(io,destination);
        boost::system::error_code error;
        session->client().assign(tcp::v4(),fd,error);
        if(error){::close(fd);throw std::runtime_error("Socket assignment: "+error.message());}
        session->start();io.run();
    }catch(const std::exception& error){log(std::string("Session failure: ")+error.what());}
}
}
