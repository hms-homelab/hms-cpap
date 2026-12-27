#pragma once
//
// SDD-090: hms-cpap's own mDNS advertisement, and this computer's addresses on
// the LAN.
//
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hms_cpap::mdns {

/// This computer's own IPv4 addresses (not loopback).
std::vector<std::string> localAddresses();

/// SDD-104 D4: the TXT records of an advertisement, in the order they are
/// sent: install_id and version always, kind when set, and card=1 while this
/// install serves its card. Nothing else changes (no mode key: an hms-cpap is
/// never offered as a Mule & Miner).
std::vector<std::pair<std::string, std::string>> txtRecords(const std::string& install_id,
                                                            const std::string& version,
                                                            const std::string& kind, bool card);

/// The advertisement, on a native or a host-network install. It answers mDNS
/// questions as they come (a thread blocked on its sockets) and announces once
/// at start. Where 5353 cannot be bound it says so and does nothing.
class Advertiser {
public:
    /// `service`: _cpapdash._tcp on the web port, for the CpapDash Home
    /// Assistant integration's zeroconf discovery. Port 5353 is opened with
    /// address reuse, so it coexists with other responders, answering only
    /// for its own service.
    /// `kind`, when set, adds a TXT kind=<kind>: Push-C3 units advertise
    /// _cpapdash._tcp too, and the integration matches kind=hms-cpap only.
    Advertiser(std::string instance, int port, std::string install_id, std::string version,
               std::string service, std::string kind = "");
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

}  // namespace hms_cpap::mdns
