#pragma once
//
// Issue #164: the archive copies an earlier build kept short.
//
// On a source that lists whole KB (an ez Share), a file the machine wrote
// after our download but inside the same KB looked current, was marked done,
// and its folder was never looked at again. The collector now holds such a
// copy to the listing's stamp, but the folders already done keep whatever
// they had. A one-time pass asks the card, once per done EDF, for the file
// from one byte before the copy's end: one byte back means it was whole, more
// means it was short and the archive takes the rest. A folder with a repaired
// file is then re-parsed, so the database gets what the archive now has.
//
// One row per (device, folder) in cpap_kb_repair, created at runtime like
// cpap_folder_listing: state "probed" (every done EDF checked, nothing
// short), "reparse" (something repaired, the night not yet re-parsed) or
// "reparsed" (handed to the re-parse). A folder with a row is never probed
// again, so the pass runs once and survives a restart part way.
//
#include "database/IDatabase.h"
#include "database/SqlDialect.h"

#include <map>
#include <string>

namespace hms_cpap::kb_repair {

inline constexpr const char* kProbed   = "probed";
inline constexpr const char* kReparse  = "reparse";
inline constexpr const char* kReparsed = "reparsed";

inline void ensureTable(IDatabase& db) {
    db.executeQuery(
        "CREATE TABLE IF NOT EXISTS cpap_kb_repair ("
        " device_id VARCHAR(128) NOT NULL,"
        " date_folder VARCHAR(8) NOT NULL,"
        " state VARCHAR(16) NOT NULL,"
        " PRIMARY KEY (device_id, date_folder))",
        {});
}

/// Every folder of [device_id] the pass has reached, with its state.
inline std::map<std::string, std::string> load(IDatabase& db, const std::string& device_id) {
    ensureTable(db);
    std::map<std::string, std::string> out;
    for (const auto& r : db.executeQuery(
             "SELECT date_folder, state FROM cpap_kb_repair WHERE device_id = " +
                 sql::param(1, db.dbType()),
             {device_id}))
        out[r["date_folder"].asString()] = r["state"].asString();
    return out;
}

inline bool save(IDatabase& db, const std::string& device_id, const std::string& date_folder,
                 const std::string& state) {
    ensureTable(db);
    const DbType dt = db.dbType();
    const std::string ins = "INSERT INTO cpap_kb_repair (device_id, date_folder, state) VALUES (" +
                            sql::param(1, dt) + ", " + sql::param(2, dt) + ", " +
                            sql::param(3, dt) + ") ";
    const std::string upsert = dt == DbType::MYSQL
        ? "ON DUPLICATE KEY UPDATE state = VALUES(state)"
        : "ON CONFLICT (device_id, date_folder) DO UPDATE SET state = excluded.state";
    return db.executeQueryChecked(ins + upsert, {device_id, date_folder, state}).ok;
}

/// YYYYMMDD -> YYYY-MM-DD, the date a re-parse takes; empty if not a folder.
inline std::string folderDate(const std::string& folder) {
    if (folder.size() != 8) return {};
    for (char c : folder)
        if (c < '0' || c > '9') return {};
    return folder.substr(0, 4) + "-" + folder.substr(4, 2) + "-" + folder.substr(6, 2);
}

}  // namespace hms_cpap::kb_repair
