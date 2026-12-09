#include "http.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <system_error>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace pis {
namespace {
struct Fd {
    int n;
    explicit Fd(int n):n(n){}
    ~Fd() { if (n>=0) close(n); }
    Fd(const Fd&)=delete;
    Fd& operator=(const Fd&)=delete;
};
constexpr size_t max_body=90*1024*1024;
struct Request {
    std::string method,target,body;
    std::map<std::string,std::string> headers;
};
struct Response {
    int status;
    std::string type,body;
};
Response json(int status,const Json& data) { return {status,"application/json",data.dump()}; }
template<class T> T decimal(const std::string& s) {
    T n{};
    auto r=std::from_chars(s.data(),s.data()+s.size(),n);
    if (s.empty() || s.front()<'0' || s.front()>'9' || r.ec!=std::errc{} || r.ptr!=s.data()+s.size())
        throw HttpError(400,"invalid number");
    return n;
}
std::vector<std::string> parts(const std::string& path) {
    std::vector<std::string> p;
    if (path.empty() || path[0]!='/') throw HttpError(400,"invalid path");
    for (size_t start=1;start<path.size();) {
        size_t end=path.find('/',start);
        p.push_back(path.substr(start,end-start));
        if (end==path.npos) break;
        start=end+1;
    }
    return p;
}
std::string lower(std::string s) {
    for (auto& c:s) c=char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
class Reader {
    int fd;
    const std::atomic<bool>& stopping;
    std::string buf;
    size_t pos=0;
    void more() {
        pollfd pfd{fd,POLLIN,0};
        for (int waited=0;;) {
            if (stopping.load(std::memory_order_relaxed)) throw HttpError(400,"server stopping");
            int ready=poll(&pfd,1,200);
            if (ready<0 && errno==EINTR) continue;
            if (ready<0) throw HttpError(400,"incomplete request");
            if (ready>0) break;
            if (++waited>=50) throw HttpError(400,"request timeout");
        }
        char b[16384];
        ssize_t n;
        do { n=recv(fd,b,sizeof(b),0); } while (n<0 && errno==EINTR);
        if (n<=0) throw HttpError(400,"incomplete request");
        if (pos) { buf.erase(0,pos); pos=0; }
        buf.append(b,n);
    }
public:
    Reader(int fd,const std::atomic<bool>& stopping):fd(fd),stopping(stopping){}
    std::string line() {
        for (;;) {
            auto end=buf.find("\r\n",pos);
            if (end!=buf.npos) {
                if (end-pos>16384) throw HttpError(400,"header too long");
                auto s=buf.substr(pos,end-pos); pos=end+2; return s;
            }
            if (buf.size()-pos>16384) throw HttpError(400,"header too long");
            more();
        }
    }
    void take(size_t n,std::string& out) {
        while (n) {
            if (buf.size()==pos) more();
            size_t len=std::min(n,buf.size()-pos);
            out.append(buf,pos,len); pos+=len; n-=len;
        }
    }
};
void send_all(int fd,const std::string& bytes) {
    for (size_t pos=0;pos<bytes.size();) {
        ssize_t n=send(fd,bytes.data()+pos,bytes.size()-pos,MSG_NOSIGNAL);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return;
        pos+=n;
    }
}
Request receive(int fd,const std::atomic<bool>& stopping) {
    Reader r(fd,stopping); Request req;
    std::istringstream line(r.line());
    std::string version,extra;
    if (!(line>>req.method>>req.target>>version) || line>>extra || (version!="HTTP/1.1" && version!="HTTP/1.0"))
        throw HttpError(400,"invalid request line");
    for (size_t size=0;;) {
        auto h=r.line(); if (h.empty()) break;
        size+=h.size()+2;
        auto sep=h.find(':');
        if (size>32768 || sep==0 || sep==h.npos) throw HttpError(400,"invalid headers");
        auto key=lower(h.substr(0,sep)), value=h.substr(sep+1);
        auto start=value.find_first_not_of(" \t");
        value=start==value.npos?"":value.substr(start,value.find_last_not_of(" \t")-start+1);
        if (!req.headers.emplace(key,value).second) throw HttpError(400,"duplicate header");
    }
    auto& h=req.headers;
    bool chunked=h.count("transfer-encoding");
    size_t n=0;
    if (h.count("content-length")) {
        if (chunked) throw HttpError(400,"ambiguous message length");
        n=decimal<size_t>(h.at("content-length"));
        if (n>max_body) throw HttpError(413,"request too large");
    }
    if (chunked && lower(h.at("transfer-encoding"))!="chunked") throw HttpError(400,"unsupported transfer encoding");
    if (h.count("expect") && lower(h.at("expect"))=="100-continue") send_all(fd,"HTTP/1.1 100 Continue\r\n\r\n");
    if (!chunked) { req.body.reserve(n); r.take(n,req.body); return req; }
    for (;;) {
        auto size=r.line(); size=size.substr(0,size.find(';'));
        auto parsed=std::from_chars(size.data(),size.data()+size.size(),n,16);
        if (parsed.ec!=std::errc{} || parsed.ptr!=size.data()+size.size()) throw HttpError(400,"invalid chunk");
        if (!n) {
            size_t trailers=0;
            for (;;) {
                auto trailer=r.line(); if (trailer.empty()) break;
                if ((trailers+=trailer.size()+2)>32768) throw HttpError(400,"trailers too long");
            }
            return req;
        }
        if (n>max_body-req.body.size()) throw HttpError(413,"request too large");
        r.take(n,req.body);
        if (!r.line().empty()) throw HttpError(400,"invalid chunk ending");
    }
}
class Sessions {
    std::mutex mutex;
    std::map<std::string,User> tokens;
public:
    Json login(const std::string& body) {
        auto req=Json::parse(body);
        auto user=req.at("username").str(), password=req.at("password").str();
        if (!((user=="admin" && password=="admin123") ||
              ((user=="user1" || user=="user2") && password=="123456")))
            throw HttpError(401,"invalid credentials");
        Fd random(open("/dev/urandom",O_RDONLY|O_CLOEXEC));
        std::array<unsigned char,32> b;
        for (size_t pos=0;pos<b.size();) {
            ssize_t n=read(random.n,b.data()+pos,b.size()-pos);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) throw std::runtime_error("session entropy unavailable");
            pos+=n;
        }
        static const char hex[]="0123456789abcdef";
        std::string token;
        for (auto c:b) { token+=hex[c>>4]; token+=hex[c&15]; }
        std::lock_guard<std::mutex> lock(mutex);
        tokens.emplace(token,User{user});
        return Obj{{"token",token},{"username",user},{"role",user=="admin"?"admin":"user"}};
    }
    User authenticate(const Request& req) {
        auto it=req.headers.find("authorization");
        if (it==req.headers.end() || it->second.compare(0,7,"Bearer ")!=0) throw HttpError(401,"unauthorized");
        std::lock_guard<std::mutex> lock(mutex);
        auto found=tokens.find(it->second.substr(7));
        if (found==tokens.end()) throw HttpError(401,"unauthorized");
        return found->second;
    }
};
Response static_file(std::vector<std::string> path) {
    if (path.empty()) path.emplace_back("index.html");
    Fd dir(open("frontend",O_RDONLY|O_DIRECTORY|O_CLOEXEC));
    if (dir.n<0) throw HttpError(404,"file not found");
    for (size_t i=0;i<path.size();++i) {
        auto& part=path[i];
        if (part.empty() || part=="." || part==".." || part.find('\0')!=part.npos)
            throw HttpError(404,"file not found");
        bool last=i+1==path.size();
        int next=openat(dir.n,part.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|(last?0:O_DIRECTORY));
        if (next<0) throw HttpError(404,"file not found");
        close(dir.n); dir.n=next;
    }
    struct stat st{};
    if (fstat(dir.n,&st)<0 || !S_ISREG(st.st_mode)) throw HttpError(404,"file not found");
    Bytes data;
    char buf[16384];
    for (;;) {
        ssize_t n=read(dir.n,buf,sizeof(buf));
        if (n<0 && errno==EINTR) continue;
        if (n<0) throw std::runtime_error("static file read failed");
        if (!n) break;
        data.append(buf,n);
    }
    static const std::map<std::string,std::string> types{
        {"html","text/html; charset=utf-8"},{"css","text/css; charset=utf-8"},{"js","application/javascript"},
        {"bmp","image/bmp"},{"png","image/png"},{"jpg","image/jpeg"},{"svg","image/svg+xml"},{"ico","image/x-icon"}};
    auto dot=path.back().rfind('.');
    auto it=types.find(dot==std::string::npos?"":lower(path.back().substr(dot+1)));
    return {200,it==types.end()?"application/octet-stream":it->second,std::move(data)};
}
Response route(Scheduler& s,Sessions& sessions,const Request& r) {
    if (r.method=="OPTIONS") return {204,"application/json",""};
    auto q=r.target.find('?');
    auto p=parts(r.target.substr(0,q));
    bool get=r.method=="GET", post=r.method=="POST";
    if (p.empty() || p[0]!="api") {
        if (!get) throw HttpError(405,"method not allowed");
        return static_file(std::move(p));
    }
    if (post && p.size()==2 && p[1]=="login") return json(200,sessions.login(r.body));
    User u=sessions.authenticate(r);
    if (post && p.size()==3 && p[1]=="fs") {
        if (p[2]=="backup") return json(200,s.backup(u));
        if (p[2]=="restore") return json(200,s.restore_backup(u));
    }
    if (p.size()>=2 && p[1]=="jobs") {
        if (p.size()==3 && post && p[2]=="cleanup") return json(200,s.cleanup(u));
        if (p.size()==3 && r.method=="DELETE") {
            std::optional<int64_t> expected_created;
            if (q!=r.target.npos) {
                auto query=r.target.substr(q+1);
                if (query.compare(0,14,"created_at_ms=")!=0) throw HttpError(400,"invalid delete query");
                expected_created=decimal<int64_t>(query.substr(14));
            }
            return json(200,s.delete_job(u,decimal<int>(p[2]),expected_created));
        }
        if (p.size()==2 && post) return json(201,s.submit(u,Json::parse(r.body)));
        if (p.size()==2 && get) return json(200,s.jobs(u));
        if (p.size()>=3 && get) {
            int id=decimal<int>(p[2]);
            if (p.size()==3) return json(200,s.detail(u,id));
            if (p.size()==4 && p[3]=="result") return {200,"image/bmp",s.image(u,id,-1)};
            if (p.size()==6 && p[3]=="tiles") {
                int t=decimal<int>(p[4]);
                if (p[5]=="image") return {200,"image/bmp",s.image(u,id,t)};
                if (p[5]=="history") return json(200,s.history(u,id,t));
            }
        }
    }
    if (p.size()==3 && get && p[1]=="cluster" && p[2]=="status") return json(200,s.cluster(u));
    if (p.size()==2 && get && p[1]=="events") {
        int64_t since=0;
        if (q!=r.target.npos) {
            auto query=r.target.substr(q+1);
            if (query.compare(0,9,"since_id=")!=0) throw HttpError(400,"invalid event query");
            since=decimal<int64_t>(query.substr(9));
        }
        return json(200,s.events(u,since));
    }
    if (p.size()==4 && post && p[1]=="workers" && p[3]=="kill") return json(200,s.kill_worker(u,decimal<int>(p[2])));
    throw HttpError(404,"endpoint not found");
}
const char* reason(int code) {
    switch(code) {
        case 200:return "OK"; case 201:return "Created"; case 204:return "No Content";
        case 400:return "Bad Request"; case 401:return "Unauthorized"; case 403:return "Forbidden";
        case 404:return "Not Found"; case 405:return "Method Not Allowed"; case 409:return "Conflict";
        case 413:return "Payload Too Large"; case 507:return "Insufficient Storage";
        default:return "Internal Server Error";
    }
}
void handle(int fd,Scheduler& s,Sessions& sessions,const std::atomic<bool>& stopping) {
    Response res;
    try { res=route(s,sessions,receive(fd,stopping)); }
    catch (const HttpError& e) { res=json(e.status,Obj{{"error",e.what()}}); }
    catch (const std::invalid_argument& e) { res=json(400,Obj{{"error",e.what()}}); }
    catch (const std::system_error& e) {
        bool full=e.code().value()==ENOSPC;
        std::cerr<<e.what()<<'\n';
        res=json(full?507:500,Obj{{"error",full?"insufficient simfs space":"storage error"}});
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<'\n'; res=json(500,Obj{{"error","internal error"}});
    }
    send_all(fd,"HTTP/1.1 "+std::to_string(res.status)+" "+reason(res.status)+"\r\nContent-Type: "+res.type+
        "\r\nContent-Length: "+std::to_string(res.body.size())+"\r\nConnection: close\r\nAccess-Control-Allow-Origin: *"
        "\r\nAccess-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\nAccess-Control-Allow-Headers: Authorization, Content-Type\r\n\r\n");
    send_all(fd,res.body);
}
}
void serve(Scheduler& s,int port,const std::atomic<bool>& stopping,const std::string& bind_addr) {
    sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_port=htons(port);
    if (inet_pton(AF_INET,bind_addr.c_str(),&addr.sin_addr)!=1)
        throw std::invalid_argument("invalid --bind IPv4 address: "+bind_addr);
    bool inherited=std::getenv("PIS_TEST_LISTENER_STDIN")!=nullptr;
    Fd listener(inherited?STDIN_FILENO:socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0));
    if (inherited) {
        sockaddr_in bound{};
        int listening=0;
        socklen_t size=sizeof(bound), opt=sizeof(listening);
        if (getsockname(listener.n,reinterpret_cast<sockaddr*>(&bound),&size)<0 ||
            getsockopt(listener.n,SOL_SOCKET,SO_ACCEPTCONN,&listening,&opt)<0 || !listening ||
            bound.sin_family!=AF_INET || bound.sin_addr.s_addr!=addr.sin_addr.s_addr ||
            bound.sin_port!=addr.sin_port || fcntl(listener.n,F_SETFD,FD_CLOEXEC)<0)
            throw std::runtime_error("invalid inherited test listener");
    } else {
        int yes=1;
        setsockopt(listener.n,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
        if (bind(listener.n,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))<0 || listen(listener.n,64)<0)
            throw std::system_error(errno,std::generic_category(),"listen");
    }
    Sessions sessions;
    std::vector<std::thread> pool;
    // Share a nonblocking listening socket. Each connection belongs to one thread.
    if (fcntl(listener.n,F_SETFL,O_NONBLOCK)<0) throw std::system_error(errno,std::generic_category(),"fcntl");
    std::atomic<bool> closing{false};
    auto serve_clients=[&] {
        pollfd ready{listener.n,POLLIN,0};
        while (!stopping.load(std::memory_order_relaxed) && !closing.load(std::memory_order_relaxed)) {
            if (poll(&ready,1,100)<=0) continue;
            Fd client(accept4(listener.n,nullptr,nullptr,SOCK_CLOEXEC));
            if (client.n<0) continue;
            timeval timeout{10,0};
            setsockopt(client.n,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
            setsockopt(client.n,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
            handle(client.n,s,sessions,stopping);
        }
    };
    std::cerr<<"Listening on port "<<port<<'\n';
    try {
        for (int i=0;i<4;++i) pool.emplace_back(serve_clients);
    } catch (...) {
        closing.store(true);
        for (auto& thread:pool) thread.join();
        throw;
    }
    for (auto& thread:pool) thread.join();
}
}
