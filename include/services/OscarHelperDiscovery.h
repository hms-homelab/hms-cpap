#pragma once
//
// SDD-081 D3: finding hms-cpap from the helper's PC, and hms-cpap's own mDNS
// advertisement.
//
// The helper's installer looks once, when its page opens (no timer):
//
//   1. mDNS: _home-assistant._tcp (the add-on's host) and _hms-cpap._tcp (a
//      native or host-network hms-cpap, Advertiser below);
//   2. a probe hello on 8894 to each host found, or else to each address of
//      this PC's own /24 that accepts a connection on 8894; an hms-cpap
//      answers {"t":"ack","hms_cpap":{name,install_id,version,helper}};
//   3. one found: used; several: a list by name; none: the address is typed.
//
// The waits here are each one look's own limits (an mDNS answer, a TCP
// connect, a probe's answer), never a schedule.
//
#include "services/OscarHelper.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hms_cpap::oscar::helper {

struct Found {
    std::string address;
    int         port{kDefaultPort};
    std::string name;
    std::string install_id;
    std::string version;
    std::string helper;   ///< the PC it already reads OSCAR on, "" for none
};
Json::Value toJson(const Found& f);

/// The source addresses of every mDNS answer naming _hms-cpap._tcp or
/// _home-assistant._tcp, within `wait`.
std::vector<std::string> mdnsHosts(std::chrono::milliseconds wait);

/// This PC's own IPv4 addresses (not loopback).
std::vector<std::string> localAddresses();
/// Every other address of the /24 of each of `own`.
std::vector<std::string> subnetOf(const std::vector<std::string>& own);

/// Those of `hosts` that accept a TCP connection on `port` within `wait`.
std::vector<std::string> acceptingOn(const std::vector<std::string>& hosts, int port, std::chrono::milliseconds wait);

/// One probe hello (X-Hms-Probe): what answered, or nullopt.
std::optional<Found> probe(const Helper::LinkFactory& factory, const std::string& host, int port,
                           const std::string& pc_name, std::chrono::milliseconds wait);

/// D3 steps 1 and 2. Every hms-cpap that answered, by address.
std::vector<Found> discover(const Helper::LinkFactory& factory, const std::string& pc_name, int port = kDefaultPort);

/// SDD-104 D4: the TXT records of an advertisement, in the order they are
/// sent: install_id and version always, kind when set, and card=1 while this
/// install serves its card. Nothing else changes (no mode key: an hms-cpap is
/// never offered as a Mule & Miner).
std::vector<std::pair<std::string, std::string>> txtRecords(const std::string& install_id,
                                                            const std::string& version,
                                                            const std::string& kind, bool card);

/// hms-cpap's _hms-cpap._tcp advertisement (D3.1), on a native or a
/// host-network install. It answers mDNS questions as they come (a thread
/// blocked on its sockets) and announces once at start. Where 5353 cannot be
/// bound it says so and does nothing.
class Advertiser {
public:
    /// `service` defaults to _hms-cpap._tcp (the OSCAR helper's). SDD-090
    /// runs a second one as _cpapdash._tcp on the web port, for the CpapDash
    /// Home Assistant integration's zeroconf discovery. Port 5353 is opened
    /// with address reuse, so several advertisers coexist, each answering
    /// only for its own service.
    /// `kind`, when set, adds a TXT kind=<kind>: Push-C3 units advertise
    /// _cpapdash._tcp too, and the integration matches kind=hms-cpap only.
    Advertiser(std::string instance, int port, std::string install_id, std::string version,
               std::string service = kMdnsService, std::string kind = "");
    ~Advertiser();
    /// SDD-104 D4: asked on every answer, so a Settings change shows at the
    /// next question. Set before start(); unset, there is no card key.
    void setCardProvider(std::function<bool()> serving);
    void start();
    void stop();

private:
    void run();
    std::string instance_, install_id_, version_, service_, kind_;
    std::function<bool()> card_;
    int port_;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    int wake_{-1};      ///< a loopback UDP socket stop() writes to
    int wake_port_{0};
};

}  // namespace hms_cpap::oscar::helper
