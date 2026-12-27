#include "services/MdnsAdvertiser.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

// mjansson/mdns, vendored (see DeviceDiscoveryService.cpp).
#include "mdns.h"

namespace hms_cpap::mdns {

namespace {

#ifdef _WIN32
void netInit() {
    static bool done = false;
    if (done) return;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) done = true;
}
void closeSock(int s) { closesocket(static_cast<SOCKET>(s)); }
#else
void netInit() {}
void closeSock(int s) { ::close(s); }
#endif

std::string ipText(uint32_t be) {
    in_addr a{};
    a.s_addr = be;
    char buf[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

/// The IPv4 interface addresses, network order.
std::vector<uint32_t> interfaces() {
    std::vector<uint32_t> out;
#ifdef _WIN32
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) == 0) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            for (auto* p = res; p; p = p->ai_next) {
                const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
                if ((ntohl(sin->sin_addr.s_addr) >> 24) != 127) out.push_back(sin->sin_addr.s_addr);
            }
            freeaddrinfo(res);
        }
    }
#else
    ifaddrs* ifa = nullptr;
    if (::getifaddrs(&ifa) != 0) return out;
    for (ifaddrs* it = ifa; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (!(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)) continue;
        out.push_back(reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
    }
    ::freeifaddrs(ifa);
#endif
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace

std::vector<std::string> localAddresses() {
    netInit();
    std::vector<std::string> out;
    for (uint32_t a : interfaces()) out.push_back(ipText(a));
    return out;
}

// ── the advertisement ───────────────────────────────────────────────────────

namespace {

struct AdvertCtx {
    std::string service;    // "_cpapdash._tcp.local."
    std::string instance;   // "<name>._cpapdash._tcp.local."
    std::string host;       // "<name>.local."
    uint16_t    port{0};
    uint32_t    addr{0};    // the interface's, network order
    std::string txt_id, txt_version, txt_kind;   // txt_kind: empty = not sent
    std::function<bool()> card;                  // SDD-104 D4: serving its card now?
    /// The TXT records of the last extras(): the records point into these, so
    /// they live as long as the context.
    std::vector<std::pair<std::string, std::string>> txt;
    std::vector<uint8_t> buf = std::vector<uint8_t>(2048);
};

std::vector<mdns_record_t> extras(AdvertCtx& c) {
    std::vector<mdns_record_t> r;
    mdns_record_t srv{};
    srv.name = {c.instance.c_str(), c.instance.size()};
    srv.type = MDNS_RECORDTYPE_SRV;
    srv.data.srv.name = {c.host.c_str(), c.host.size()};
    srv.data.srv.port = c.port;
    srv.rclass = 0;
    srv.ttl = 0;
    r.push_back(srv);
    mdns_record_t a{};
    a.name = {c.host.c_str(), c.host.size()};
    a.type = MDNS_RECORDTYPE_A;
    a.data.a.addr.sin_family = AF_INET;
    a.data.a.addr.sin_addr.s_addr = c.addr;
#ifdef __APPLE__
    a.data.a.addr.sin_len = sizeof(sockaddr_in);
#endif
    r.push_back(a);
    c.txt = txtRecords(c.txt_id, c.txt_version, c.txt_kind, c.card && c.card());
    for (const auto& [k, v] : c.txt) {
        mdns_record_t t{};
        t.name = {c.instance.c_str(), c.instance.size()};
        t.type = MDNS_RECORDTYPE_TXT;
        t.data.txt.key = {k.c_str(), k.size()};
        t.data.txt.value = {v.c_str(), v.size()};
        r.push_back(t);
    }
    return r;
}

mdns_record_t ptrRecord(AdvertCtx& c) {
    mdns_record_t p{};
    p.name = {c.service.c_str(), c.service.size()};
    p.type = MDNS_RECORDTYPE_PTR;
    p.data.ptr.name = {c.instance.c_str(), c.instance.size()};
    return p;
}

int onQuestion(int sock, const struct sockaddr* from, size_t addrlen, mdns_entry_type_t entry, uint16_t query_id,
               uint16_t rtype, uint16_t rclass, uint32_t, const void* data, size_t size, size_t name_offset, size_t,
               size_t, size_t, void* user) {
    if (entry != MDNS_ENTRYTYPE_QUESTION) return 0;
    auto& c = *static_cast<AdvertCtx*>(user);
    char namebuf[256];
    size_t off = name_offset;
    const mdns_string_t name = mdns_string_extract(data, size, &off, namebuf, sizeof(namebuf));
    const std::string asked(name.str, name.length);
    const auto same = [&](const std::string& s) {
        if (s.size() != asked.size()) return false;
        for (size_t i = 0; i < s.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(asked[i])))
                return false;
        return true;
    };
    const bool unicast = (rclass & MDNS_UNICAST_RESPONSE) != 0;
    auto add = extras(c);
    mdns_record_t answer{};
    if (same("_services._dns-sd._udp.local.") && (rtype == MDNS_RECORDTYPE_PTR || rtype == MDNS_RECORDTYPE_ANY)) {
        answer.name = name;
        answer.type = MDNS_RECORDTYPE_PTR;
        answer.data.ptr.name = {c.service.c_str(), c.service.size()};
        add.clear();
    } else if (same(c.service) && (rtype == MDNS_RECORDTYPE_PTR || rtype == MDNS_RECORDTYPE_ANY)) {
        answer = ptrRecord(c);
    } else if (same(c.instance) && (rtype == MDNS_RECORDTYPE_SRV || rtype == MDNS_RECORDTYPE_ANY)) {
        answer = add.front();
        add.erase(add.begin());
    } else if (same(c.host) && (rtype == MDNS_RECORDTYPE_A || rtype == MDNS_RECORDTYPE_ANY)) {
        answer = add[1];
        add.clear();
    } else {
        return 0;
    }
    if (unicast)
        mdns_query_answer_unicast(sock, from, addrlen, c.buf.data(), c.buf.size(), query_id,
                                  static_cast<mdns_record_type_t>(rtype), name.str, name.length, answer, nullptr, 0,
                                  add.data(), add.size());
    else
        mdns_query_answer_multicast(sock, c.buf.data(), c.buf.size(), answer, nullptr, 0, add.data(), add.size());
    return 0;
}

std::string label(const std::string& s) {
    std::string out;
    for (unsigned char ch : s)
        if (std::isalnum(ch) || ch == '-') out.push_back(static_cast<char>(ch));
    return out.empty() ? "hms-cpap" : out.substr(0, 60);
}

}  // namespace

std::vector<std::pair<std::string, std::string>> txtRecords(const std::string& install_id,
                                                            const std::string& version,
                                                            const std::string& kind, bool card) {
    std::vector<std::pair<std::string, std::string>> out{{"install_id", install_id}, {"version", version}};
    if (!kind.empty()) out.emplace_back("kind", kind);
    if (card) out.emplace_back("card", "1");
    return out;
}

Advertiser::Advertiser(std::string instance, int port, std::string install_id, std::string version,
                       std::string service, std::string kind)
    : instance_(label(instance)), install_id_(std::move(install_id)), version_(std::move(version)),
      service_(std::move(service)), kind_(std::move(kind)), port_(port) {}

Advertiser::~Advertiser() { stop(); }

void Advertiser::setCardProvider(std::function<bool()> serving) { card_ = std::move(serving); }

void Advertiser::start() {
    if (worker_.joinable()) return;
    netInit();
    // The wake socket: stop() sends it one byte, which ends the select below.
    wake_ = static_cast<int>(::socket(AF_INET, SOCK_DGRAM, 0));
    if (wake_ >= 0) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        socklen_t len = sizeof(sa);
        if (::bind(wake_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0 &&
            ::getsockname(wake_, reinterpret_cast<sockaddr*>(&sa), &len) == 0)
            wake_port_ = ntohs(sa.sin_port);
    }
    stop_ = false;
    worker_ = std::thread([this] { run(); });
}

void Advertiser::stop() {
    stop_ = true;
    if (wake_ >= 0 && wake_port_) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons(static_cast<uint16_t>(wake_port_));
        const char b = 1;
        ::sendto(wake_, &b, 1, 0, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    }
    if (worker_.joinable()) worker_.join();
    if (wake_ >= 0) closeSock(wake_);
    wake_ = -1;
}

void Advertiser::run() {
    std::vector<std::pair<int, std::unique_ptr<AdvertCtx>>> socks;
    for (uint32_t ifaddr : interfaces()) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = ifaddr;
        sa.sin_port = htons(MDNS_PORT);
#ifdef __APPLE__
        sa.sin_len = sizeof(sockaddr_in);
#endif
        const int s = mdns_socket_open_ipv4(&sa);
        if (s < 0) continue;
        auto c = std::make_unique<AdvertCtx>();
        c->service = service_ + ".";
        c->instance = instance_ + "." + c->service;
        c->host = instance_ + ".local.";
        c->port = static_cast<uint16_t>(port_);
        c->addr = ifaddr;
        c->txt_id = install_id_;
        c->txt_version = version_;
        c->txt_kind = kind_;
        c->card = card_;
        // Announced once, at start (an event); after that only answers.
        auto add = extras(*c);
        mdns_announce_multicast(s, c->buf.data(), c->buf.size(), ptrRecord(*c), nullptr, 0, add.data(), add.size());
        socks.emplace_back(s, std::move(c));
    }
    if (socks.empty()) {
        std::cout << "mDNS: port 5353 not available here; not advertised" << std::endl;
        return;
    }
    std::cout << "mDNS: advertised as " << instance_ << "." << service_ << " on port " << port_ << std::endl;
    std::vector<uint8_t> buf(4096);
    while (!stop_) {
        fd_set fds;
        FD_ZERO(&fds);
        int maxfd = 0;
        for (const auto& [s, c] : socks) {
            FD_SET(s, &fds);
            maxfd = std::max(maxfd, s);
        }
        if (wake_ >= 0) {
            FD_SET(wake_, &fds);
            maxfd = std::max(maxfd, wake_);
        }
        // Blocked until a question or stop(): no timeout.
        if (::select(maxfd + 1, &fds, nullptr, nullptr, nullptr) < 0) break;
        if (stop_) break;
        for (auto& [s, c] : socks)
            if (FD_ISSET(s, &fds)) mdns_socket_listen(s, buf.data(), buf.size(), onQuestion, c.get());
        if (wake_ >= 0 && FD_ISSET(wake_, &fds)) {
            char b[16];
            ::recv(wake_, b, sizeof(b), 0);
        }
    }
    for (auto& [s, c] : socks) {
        auto add = extras(*c);
        mdns_goodbye_multicast(s, c->buf.data(), c->buf.size(), ptrRecord(*c), nullptr, 0, add.data(), add.size());
        mdns_socket_close(s);
    }
}

}  // namespace hms_cpap::mdns
