#pragma once

#include "clients/PrismaProtocol.h"

#include <json/json.h>

#include <ctime>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace hms_cpap {

/**
 * SDD-085 D1: the prisma's live figures while the blower runs, from the line
 * of values it pushes about once a second (mask fit, leak, breath rate,
 * pressure). Nothing here reads the machine: values and therapy changes go
 * in, a snapshot comes out, so the unit suite feeds it directly.
 *
 * It answers GET /api/prisma/live for the Dashboard card, the way
 * As11LiveStats answers /api/as11/live.
 */
class PrismaLiveStats {
public:
    using Now = std::function<long long()>;

    explicit PrismaLiveStats(Now now = [] { return static_cast<long long>(std::time(nullptr)); });

    struct Snapshot {
        bool connected = false;          // the reader holds a link to the machine now
        std::string therapy = "unknown"; // "therapy", "idle", "unknown"
        bool streaming = false;          // therapy on and a line of values has come
        long long updated_at = 0;        // wall seconds of the last line; 0: none
        std::optional<int> mask_level;   // 1..4
        std::optional<double> leak;      // the machine's mean leak figure (unit not confirmed)
        std::optional<double> pressure_hpa;
        std::optional<double> breath_rate;
        std::optional<bool> soft_start_running;
    };

    void connected(bool up);
    /// Therapy started or ended: what was shown is forgotten either way.
    void therapy(prisma::Therapy t);
    /// One onlinevalues_set line. A value it does not carry keeps its last.
    void values(const prisma::OnlineValues& v);

    Snapshot snapshot() const;
    Json::Value toJson(bool enabled) const;
    static Json::Value toJson(const Snapshot& s, bool enabled, long long now_s);

private:
    Now now_;
    mutable std::mutex mu_;
    Snapshot s_;
};

}  // namespace hms_cpap
