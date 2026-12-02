#include "sleepbridge/RebuildWorker.h"

#include "sleepbridge/LearnedFiles.h"

#include <json/json.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <tuple>
#include <vector>

namespace hms_cpap::sleepbridge {

namespace fs = std::filesystem;

namespace {

std::optional<int64_t> toInt(const std::string& s) {
    if (s.empty() || s.size() > 18) return std::nullopt;
    int64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + (c - '0');
    }
    return v;
}

// "<first>-<last>.cys"
std::optional<std::pair<int64_t, int64_t>> batchRange(const std::string& name) {
    if (name.size() < 5 || name.substr(name.size() - 4) != ".cys") return std::nullopt;
    const std::string stem = name.substr(0, name.size() - 4);
    const auto dash = stem.find('-');
    if (dash == std::string::npos) return std::nullopt;
    const auto a = toInt(stem.substr(0, dash));
    const auto b = toInt(stem.substr(dash + 1));
    if (!a || !b || *b < *a) return std::nullopt;
    return std::make_pair(*a, *b);
}

// "<next>-<ms>-<n>.json": fed before the record with sequence <next>.
std::optional<std::tuple<int64_t, int64_t, int64_t>> cardKey(const std::string& name) {
    if (name.size() < 6 || name.substr(name.size() - 5) != ".json") return std::nullopt;
    const std::string stem = name.substr(0, name.size() - 5);
    const auto d1 = stem.find('-');
    const auto d2 = d1 == std::string::npos ? d1 : stem.find('-', d1 + 1);
    if (d2 == std::string::npos) return std::nullopt;
    const auto a = toInt(stem.substr(0, d1));
    const auto b = toInt(stem.substr(d1 + 1, d2 - d1 - 1));
    const auto c = toInt(stem.substr(d2 + 1));
    if (!a || !b || !c) return std::nullopt;
    return std::make_tuple(*a, *b, *c);
}

bool readAll(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

}  // namespace

bool safeCardPath(const std::string& path) {
    if (path.empty() || path.size() > 255 || path.front() == '/') return false;
    if (path.find('\\') != std::string::npos || path.find(':') != std::string::npos) return false;
    if (path.find('\0') != std::string::npos) return false;
    size_t start = 0;
    bool   first = true;
    for (;;) {
        const auto end = path.find('/', start);
        const std::string seg =
            path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (first) {
            std::string low = seg;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (low == "batches") return false;
            first = false;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

std::string geometryJson(const RebuildGeometry& g) {
    Json::Value v(Json::objectValue);
    v["sectors_per_cluster"] = g.sectors_per_cluster;
    v["data_begin_lba"]      = g.data_begin_lba;
    v["root_cluster"]        = g.root_cluster;
    v["fat_begin_lba"]       = g.fat_begin_lba;
    v["fat_sectors"]         = g.fat_sectors;
    v["fats"]                = g.fats;
    v["cluster_count"]       = g.cluster_count;
    v["cid"]                 = g.cid;
    v["origin"]              = g.origin;
    v["confirmed_by"]        = g.confirmed_by;
    v["session"]             = g.session;
    v["since"]               = static_cast<Json::UInt64>(g.since);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = " ";
    return Json::writeString(wb, v) + "\n";
}

std::optional<RebuildGeometry> parseGeometryJson(const std::string& text) {
    Json::Value v;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream in(text);
    if (!Json::parseFromStream(rb, in, &v, &errs) || !v.isObject()) return std::nullopt;
    auto u32 = [&v](const char* key, uint32_t& out) {
        if (!v.isMember(key) || !v[key].isUInt()) return false;
        out = v[key].asUInt();
        return true;
    };
    auto str = [&v](const char* key, std::string& out) {
        if (!v.isMember(key) || !v[key].isString()) return false;
        out = v[key].asString();
        return true;
    };
    RebuildGeometry g;
    if (!u32("sectors_per_cluster", g.sectors_per_cluster) || !u32("data_begin_lba", g.data_begin_lba) ||
        !u32("root_cluster", g.root_cluster) || !u32("fat_begin_lba", g.fat_begin_lba) ||
        !u32("fat_sectors", g.fat_sectors) || !u32("fats", g.fats) ||
        !u32("cluster_count", g.cluster_count) || !str("cid", g.cid) || !str("origin", g.origin) ||
        !str("confirmed_by", g.confirmed_by) || !u32("session", g.session) ||
        !v.isMember("since") || !v["since"].isUInt64())
        return std::nullopt;
    g.since = v["since"].asUInt64();
    const uint32_t spc = g.sectors_per_cluster;
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0 || g.data_begin_lba == 0 || g.root_cluster < 2)
        return std::nullopt;
    return g;
}

RebuildWorker::RebuildWorker(BatchStore& store, std::string sender, const RebuilderFactory& factory)
    : store_(store), sender_(std::move(sender)) {
    const fs::path bdir = store_.batchesDir(sender_);
    RebuildStart   start;
    std::string    text;
    if (readAll(bdir / kGeometryFile, text)) {
        if (const auto g = parseGeometryJson(text)) {
            geometry_      = *g;
            start.geometry = *g;
        } else {
            std::cout << "[sleepbridge] " << sender_ << " batches/" << kGeometryFile
                      << " is not a geometry, ignored; the bank will establish it again" << std::endl;
        }
    }
    // A build before the geometry file kept the rebuild's opaque state; read
    // once, replaced by the file after the next look.
    if (!start.geometry.valid()) readAll(bdir / "rebuild.state", start.legacy_state);
    if (factory) rebuilder_ = factory(start);
    if (rebuilder_) loadLearned();
}

void RebuildWorker::loadLearned() {
    const fs::path bdir = store_.batchesDir(sender_);
    const fs::path path = bdir / kBridgeLearned;
    std::error_code ec;
    if (!fs::exists(path, ec)) return;
    const Json::Value held = readBridgeLearned(bdir.string());
    learned_.summary       = held;
    auto notFed = [this](const char* state, const std::string& why) {
        learned_.state = state;
        learned_.why   = why;
        std::cout << "[sleepbridge] " << sender_ << " learned card not fed: " << why << std::endl;
    };
    std::string bytes, why;
    if (!readAll(path, bytes)) return notFed("unreadable", "the learned card could not be read");
    const auto card = decodeLearnedCard(bytes, &why);
    if (!card) return notFed("unreadable", why);
    learned_.summary = learnedSummary(*card);
    if (!card->fat32()) return notFed("fat16", "the card is FAT16; the rebuild reads FAT32 cards");
    // SDD-061 D7, a layout the bridge read from its own card wins, is decided
    // by the rebuild at the read's place in the stream (applyLearned), not
    // here: the layout the bridge holds now may be a later card's.
    // The read applies at its place in the stream; one kept before that
    // place was recorded has none.
    if (!held.isObject() || !held[kLearnedAfterSeq].isIntegral())
        return notFed("no_position",
                      "the card read was kept before its place in the stream was recorded; "
                      "re-upload the card read");
    learned_.summary[kLearnedAfterSeq] = held[kLearnedAfterSeq];
    learned_after_ = held[kLearnedAfterSeq].asInt64();

    RebuildCardRead read;
    read.partition_lba       = card->partition_lba;
    read.sectors_per_cluster = card->sectors_per_cluster;
    read.data_begin_lba      = card->data_begin_lba;
    read.root_cluster        = card->root_cluster ? card->root_cluster : 2;
    read.sectors             = card->sectors;

    // SDD-061 D9: the learned files' contents, at their sectors, laid in right
    // after the learned sectors: a file the machine appends to every night is
    // whole from its first captured write on. Every captured write after the
    // read still outranks them.
    std::string blob;
    if (fs::exists(bdir / kBridgeLearnedFiles, ec) && readAll(bdir / kBridgeLearnedFiles, blob)) {
        const auto files = decodeLearnedFiles(blob, &why);
        if (!files) {
            std::cout << "[sleepbridge] " << sender_ << " learned files not fed: " << why << std::endl;
        } else {
            auto seed = seedLearnedFiles(*card, *files);
            learned_.files         = seed.files;
            learned_.file_sectors  = static_cast<int>(seed.sectors.size());
            learned_.files_skipped = seed.skipped;
            std::cout << "[sleepbridge] " << sender_ << " learned files: " << seed.files << " of "
                      << files->size() << " file(s), " << seed.sectors.size() << " sector(s)"
                      << std::endl;
            for (const auto& s : seed.skipped)
                std::cout << "[sleepbridge] " << sender_ << "   not fed: " << s << std::endl;
            for (auto& s : seed.sectors) read.sectors.push_back(std::move(s));
        }
    }
    learned_read_  = std::move(read);
    learned_.state = "pending";
    std::cout << "[sleepbridge] " << sender_ << " learned card (" << card->sectors.size()
              << " sector(s), layout " << card->sectors_per_cluster << ':' << card->data_begin_lba
              << ", volume " << card->volume_serial << ") applies after seq " << learned_after_
              << std::endl;
}

void RebuildWorker::applyLearned(int64_t seq, StepReport& r) {
    const bool applied = rebuilder_->cardRead(static_cast<uint64_t>(seq), *learned_read_);
    const int  card_sectors =
        static_cast<int>(learned_read_->sectors.size()) - learned_.file_sectors;
    learned_read_.reset();
    if (!applied) {
        learned_.state = "another_layout";
        learned_.why   = "the bridge read another layout from the card's own boot sector";
        std::cout << "[sleepbridge] " << sender_ << " learned card not fed at seq " << seq << ": "
                  << learned_.why << std::endl;
        return;
    }
    learned_.state   = "fed";
    learned_.sectors = card_sectors;
    r.learned_fed += learned_.sectors + learned_.file_sectors;
    std::cout << "[sleepbridge] " << sender_ << " learned card fed at seq " << seq << ": "
              << learned_.sectors << " sector(s), " << learned_.file_sectors
              << " learned file sector(s)" << std::endl;
}

void RebuildWorker::feedBatchFile(const std::string& path, StepReport& r) {
    std::string bytes;
    Batch       b;
    if (!readAll(path, bytes) ||
        parseBatch(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), b) !=
            BatchError::None ||
        b.records.empty()) {
        ++r.unreadable;
        std::cout << "[sleepbridge] " << sender_ << " banked file unreadable, skipped: " << path
                  << std::endl;
        return;
    }
    for (size_t i = 0; i < b.records.size(); i++) {
        const auto seq = static_cast<int64_t>(b.first_sequence + i);
        if (fed_through_ && seq <= *fed_through_) {
            ++r.records_skipped;
            continue;
        }
        // SDD-061: the card read, just before the first record past its place.
        if (learned_read_ && seq > learned_after_) applyLearned(seq, r);
        rebuilder_->record(static_cast<uint64_t>(seq), b.records[i].lba, b.records[i].data, b.reads);
        fed_through_ = seq;
        ++r.records_fed;
    }
    ++r.batches_fed;
}

StepReport RebuildWorker::step(bool force) {
    StepReport r;
    if (!rebuilder_) return r;
    r.catch_up  = first_step_;
    first_step_ = false;
    const fs::path bdir = store_.batchesDir(sender_);

    // What was banked since the last step, in the order it belongs in the
    // stream: a batch at its first sequence, a statement just before the
    // sequence it was banked ahead of.
    struct Item {
        int64_t     at;
        int         order;   // 0: a card statement, 1: a batch, at the same `at`
        int64_t     t1{0}, t2{0};
        std::string path;
        std::string name;
    };
    std::vector<Item> items;
    std::error_code   ec;
    for (const auto& e : fs::directory_iterator(bdir, ec)) {
        if (!e.is_regular_file()) continue;
        const auto name = e.path().filename().string();
        if (fed_files_.count(name)) continue;
        if (const auto rg = batchRange(name))
            items.push_back({rg->first, 1, rg->second, 0, e.path().string(), name});
    }
    for (const auto& e : fs::directory_iterator(bdir / "cards", ec)) {
        if (!e.is_regular_file()) continue;
        const auto name = "cards/" + e.path().filename().string();
        if (fed_files_.count(name)) continue;
        if (const auto k = cardKey(e.path().filename().string()))
            items.push_back({std::get<0>(*k), 0, std::get<1>(*k), std::get<2>(*k),
                             e.path().string(), name});
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        return std::tie(a.at, a.order, a.t1, a.t2) < std::tie(b.at, b.order, b.t1, b.t2);
    });

    for (const auto& it : items) {
        if (it.order == 0) {
            std::string text, why;
            const auto card = readAll(it.path, text) ? parseCardStatement(text, &why) : std::nullopt;
            if (card) {
                rebuilder_->card(*card);
                ++r.cards_fed;
            } else {
                ++r.unreadable;
            }
        } else {
            feedBatchFile(it.path, r);
        }
        fed_files_.insert(it.name);
    }

    // SDD-061: a card read whose place every banked record has reached is the
    // newest thing this bridge holds. It applies now, at the next sequence
    // after its place, ahead of any record still to come, instead of waiting
    // for the bridge's next batch.
    bool read_now = false;
    if (learned_read_ && fed_through_.value_or(0) >= learned_after_) {
        applyLearned(learned_after_ + 1, r);
        read_now = true;
    }

    if (items.empty() && !force && !read_now) return r;

    const RebuildLook look = rebuilder_->look();
    r.looked         = true;
    r.machine        = look.machine;
    r.holding        = look.holding;
    r.holding_reason = look.holding_reason;
    r.held_records   = look.held_records;
    r.held_files     = look.held.size();
    r.complete_files = look.complete_files;

    const fs::path root = store_.cardRoot(sender_);
    std::set<std::string> replaced;
    for (const auto& f : look.files) {
        if (!safeCardPath(f.path) || (!f.cut_from.empty() && !safeCardPath(f.cut_from))) {
            ++r.refused_paths;
            std::cout << "[sleepbridge] " << sender_ << " refused a path: " << f.path << std::endl;
            continue;
        }
        std::string err;
        if (!durableWrite((root / fs::path(f.path)).string(), f.bytes.data(), f.bytes.size(),
                          &err)) {
            std::cout << "[sleepbridge] " << sender_ << " " << f.path << " not written: " << err
                      << std::endl;
            continue;
        }
        ++r.written;
        r.written_paths.push_back(f.path);
        if (!f.cut_from.empty()) replaced.insert(f.cut_from);
    }
    // The pieces are on disk; the file they replace goes after them.
    for (const auto& p : replaced) {
        std::error_code rec;
        if (fs::remove(root / fs::path(p), rec)) ++r.removed;
    }

    Json::Value held(Json::arrayValue);
    for (const auto& h : look.held) {
        Json::Value v(Json::objectValue);
        v["path"]            = h.path;
        v["size"]            = static_cast<Json::UInt64>(h.size);
        v["missing_sectors"] = static_cast<Json::UInt64>(h.missing_sectors);
        held.append(v);
    }
    Json::StreamWriterBuilder wb;
    wb["indentation"] = " ";
    const std::string held_text = Json::writeString(wb, held);
    std::string err;
    if (held_text != held_json_ &&
        durableWrite((bdir / "held.json").string(), held_text.data(), held_text.size(), &err))
        held_json_ = held_text;

    // The geometry, durably, when it is first established or changes: a
    // later boot sector that says otherwise rewrites it.
    r.geometry = look.geometry;
    if (look.geometry.valid() && look.geometry != geometry_) {
        const std::string text = geometryJson(look.geometry);
        if (durableWrite((bdir / kGeometryFile).string(), text.data(), text.size(), &err)) {
            std::cout << "[sleepbridge] " << sender_ << " geometry "
                      << look.geometry.sectors_per_cluster << ':' << look.geometry.data_begin_lba
                      << " (" << look.geometry.origin << ", confirmed by " << look.geometry.confirmed_by
                      << " in session " << look.geometry.session << ") kept in batches/"
                      << kGeometryFile << std::endl;
            geometry_ = look.geometry;
            std::error_code rec;
            fs::remove(bdir / "rebuild.state", rec);   // the older form of the same
        } else {
            std::cout << "[sleepbridge] " << sender_ << " batches/" << kGeometryFile
                      << " not written: " << err << std::endl;
        }
    }
    return r;
}

}  // namespace hms_cpap::sleepbridge
