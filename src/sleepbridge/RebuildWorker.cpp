#include "sleepbridge/RebuildWorker.h"

#include "sleepbridge/LearnedFiles.h"
#include "sleepbridge/StrBase.h"
#include "utils/ConfigManager.h"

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
    start.replay = [this](uint64_t from, uint64_t to, const RebuildStart::Record& record) {
        replay(from, to, record);
    };
    if (factory) rebuilder_ = factory(start);
    if (rebuilder_) {
        loadLearned();
        loadForgotten();
        loadAddressing();
        startMount(-1, nullptr);   // records before any statement
    }
}

// ── cpapdash-coyote SDD-019: byte-addressed cards ──────────────────────────

void RebuildWorker::loadAddressing() {
    proved_.clear();
    std::string text;
    if (!readAll(fs::path(store_.batchesDir(sender_)) / kAddressingFile, text)) return;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream in(text);
    Json::Value v;
    if (!Json::parseFromStream(rb, in, &v, &errs) || !v.isObject()) return;
    for (const auto& k : v.getMemberNames()) {
        if (!v[k].isString() || v[k].asString() != "byte") continue;
        try {
            proved_[std::stoll(k)] = addressing::Mode::Byte;
        } catch (...) {
        }
    }
}

void RebuildWorker::saveAddressing() {
    Json::Value v(Json::objectValue);
    for (const auto& [at, mode] : proved_)
        if (mode == addressing::Mode::Byte) v[std::to_string(at)] = "byte";
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    const std::string text = Json::writeString(wb, v);
    std::string err;
    if (!durableWrite((fs::path(store_.batchesDir(sender_)) / kAddressingFile).string(), text.data(),
                      text.size(), &err))
        std::cout << "[sleepbridge] " << sender_ << " batches/" << kAddressingFile
                  << " not written: " << err << std::endl;
}

void RebuildWorker::startMount(int64_t at, const CardStatement* card) {
    mount_at_      = at;
    volume_end_    = 0;
    mount_records_ = 0;
    mode_          = card ? addressing::ofStatement(card->ccs, card->csd) : addressing::Mode::Unknown;
    if (mode_ == addressing::Mode::Unknown) {
        const auto p = proved_.find(at);
        if (p != proved_.end()) mode_ = p->second;
    }
    if (mode_ == addressing::Mode::Byte)
        std::cout << "[sleepbridge] " << sender_ << " mount at seq " << at
                  << " is byte-addressed (" << (card && card->ccs ? "its statement says so" : "its records said so")
                  << "): addresses are divided by 512" << std::endl;
}

void RebuildWorker::giveStrBase() {
    if (str_base_given_ || !rebuilder_) return;
    const std::string root = store_.cardRoot(sender_);
    std::string why;
    const auto base = findStrBase(
        strBaseCandidates(root, store_.batchesDir(sender_), ConfigManager::get("CPAP_ARCHIVE_DIR", "")),
        cardSerial(root), &why);
    if (!base) {
        if (!why.empty() && why != str_base_why_) {
            str_base_why_ = why;
            std::cout << "[sleepbridge] " << sender_ << " no whole STR to rebuild from: " << why
                      << std::endl;
        }
        return;
    }
    if (!rebuilder_->baseFile("STR.edf", base->bytes)) return;
    str_base_given_ = true;
    std::cout << "[sleepbridge] " << sender_ << " STR.edf will be rebuilt over " << base->path << " ("
              << base->bytes.size() << " bytes)" << std::endl;
}

void RebuildWorker::loadForgotten() {
    pending_forgets_.clear();
    std::string text;
    if (!readAll(fs::path(store_.batchesDir(sender_)) / kForgottenFile, text)) return;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream in(text);
    Json::Value v;
    if (!Json::parseFromStream(rb, in, &v, &errs) || !v.isArray()) return;
    for (const auto& e : v)
        if (e.isObject() && e["key"].isString() && e["after_seq"].isIntegral())
            pending_forgets_.push_back({e["after_seq"].asInt64(), e["key"].asString()});
    std::stable_sort(pending_forgets_.begin(), pending_forgets_.end(),
                     [](const PendingForget& a, const PendingForget& b) { return a.after < b.after; });
}

// Each forget whose place the stream has reached (`seq` is the last record
// fed), in order: the card's image goes, so it starts over when seen again.
void RebuildWorker::applyForgetsThrough(int64_t seq) {
    while (!pending_forgets_.empty() && seq >= pending_forgets_.front().after) {
        const auto f = pending_forgets_.front();
        pending_forgets_.erase(pending_forgets_.begin());
        uint32_t spc = 0, data_begin = 0;
        std::string volume;
        if (!parseCardKey(f.key, spc, data_begin, volume)) continue;
        const bool gone = rebuilder_->forgetCard(spc, data_begin, volume);
        std::cout << "[sleepbridge] " << sender_ << " card " << f.key << " forgotten at seq " << seq
                  << (gone ? "" : " (not parked there)") << std::endl;
    }
}

void RebuildWorker::loadLearned() {
    // platform SDD-074 D4: every card read the bridge keeps, one per card, in
    // the order of their places in its stream. The status follows the newest.
    pending_reads_.clear();
    for (const auto& kept : keptReads(store_.batchesDir(sender_)))
        if (auto p = loadRead(kept)) pending_reads_.push_back(std::move(*p));
    std::stable_sort(pending_reads_.begin(), pending_reads_.end(),
                     [](const PendingRead& a, const PendingRead& b) { return a.after < b.after; });
}

std::optional<RebuildWorker::PendingRead> RebuildWorker::loadRead(const KeptRead& kept) {
    const fs::path path = kept.cbl1;
    std::error_code ec;
    const Json::Value held = kept.meta;
    if (kept.newest) learned_.summary = held;
    auto notFed = [this, &kept](const char* state, const std::string& why) -> std::optional<PendingRead> {
        if (kept.newest) {
            learned_.state = state;
            learned_.why   = why;
        }
        std::cout << "[sleepbridge] " << sender_ << " learned card"
                  << (kept.key.empty() ? std::string() : " " + kept.key) << " not fed: " << why
                  << std::endl;
        return std::nullopt;
    };
    std::string bytes, why;
    if (!readAll(path, bytes)) return notFed("unreadable", "the learned card could not be read");
    const auto card = decodeLearnedCard(bytes, &why);
    if (!card) return notFed("unreadable", why);
    LearnedUse use;
    use.summary = learnedSummary(*card);
    if (kept.newest) learned_.summary = use.summary;
    if (!card->fat32()) return notFed("fat16", "the card is FAT16; the rebuild reads FAT32 cards");
    // SDD-061 D7, a layout the bridge read from its own card wins, is decided
    // by the rebuild at the read's place in the stream (applyLearned), not
    // here: the layout the bridge holds now may be a later card's.
    // The read applies at its place in the stream. One kept before that place
    // was recorded (hms-cpap 7.6 and older) applies first, ahead of the whole
    // stream, as those builds fed it, so an update does not drop it.
    const bool    placed = held.isObject() && held[kLearnedAfterSeq].isIntegral();
    const int64_t after  = placed ? held[kLearnedAfterSeq].asInt64() : 0;
    if (!placed)
        std::cout << "[sleepbridge] " << sender_ << " learned card"
                  << (kept.key.empty() ? std::string() : " " + kept.key)
                  << " kept before its place was recorded: applies first" << std::endl;
    if (kept.newest) learned_.summary[kLearnedAfterSeq] = static_cast<Json::Int64>(after);
    PendingRead pending;
    pending.after  = after;
    pending.newest = kept.newest;
    pending.key    = kept.key;

    RebuildCardRead& read = pending.read;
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
    if (!kept.files.empty() && fs::exists(kept.files, ec) && readAll(kept.files, blob)) {
        const auto files = decodeLearnedFiles(blob, &why);
        if (!files) {
            std::cout << "[sleepbridge] " << sender_ << " learned files not fed: " << why << std::endl;
        } else {
            auto seed            = seedLearnedFiles(*card, *files);
            pending.file_sectors = static_cast<int>(seed.sectors.size());
            if (kept.newest) {
                learned_.files         = seed.files;
                learned_.file_sectors  = pending.file_sectors;
                learned_.files_skipped = seed.skipped;
            }
            std::cout << "[sleepbridge] " << sender_ << " learned files: " << seed.files << " of "
                      << files->size() << " file(s), " << seed.sectors.size() << " sector(s)"
                      << std::endl;
            for (const auto& s : seed.skipped)
                std::cout << "[sleepbridge] " << sender_ << "   not fed: " << s << std::endl;
            for (auto& s : seed.sectors) read.sectors.push_back(std::move(s));
        }
    }
    if (kept.newest) learned_.state = "pending";
    std::cout << "[sleepbridge] " << sender_ << " learned card (" << card->sectors.size()
              << " sector(s), layout " << card->sectors_per_cluster << ':' << card->data_begin_lba
              << ", volume " << card->volume_serial << ") applies after seq " << pending.after
              << std::endl;
    return pending;
}

void RebuildWorker::applyLearned(int64_t seq, StepReport& r) {
    PendingRead p = std::move(pending_reads_.front());
    pending_reads_.erase(pending_reads_.begin());
    const bool applied     = rebuilder_->cardRead(static_cast<uint64_t>(seq), p.read);
    const int card_sectors = static_cast<int>(p.read.sectors.size()) - p.file_sectors;
    if (!applied) {
        if (p.newest) {
            learned_.state = "another_layout";
            learned_.why   = "the bridge read another layout from the card's own boot sector";
        }
        std::cout << "[sleepbridge] " << sender_ << " learned card not fed at seq " << seq << ": "
                  << "the bridge read another layout from the card's own boot sector" << std::endl;
        return;
    }
    if (p.newest) {
        learned_.state   = "fed";
        learned_.sectors = card_sectors;
    }
    r.learned_fed += card_sectors + p.file_sectors;
    std::cout << "[sleepbridge] " << sender_ << " learned card"
              << (p.key.empty() ? std::string() : " " + p.key) << " fed at seq " << seq << ": "
              << card_sectors << " sector(s), " << p.file_sectors << " learned file sector(s)"
              << std::endl;
}

void RebuildWorker::replay(uint64_t from, uint64_t to, const RebuildStart::Record& record) const {
    const fs::path bdir = store_.batchesDir(sender_);
    const auto lo = static_cast<int64_t>(from);
    const auto hi = static_cast<int64_t>(to);
    auto it = std::lower_bound(fed_.begin(), fed_.end(), lo,
                               [](const Fed& f, int64_t seq) { return f.last < seq; });
    for (size_t k = static_cast<size_t>(it - fed_.begin()); k < fed_.size() && fed_[k].first <= hi; ++k) {
        const Fed   f = fed_[k];
        std::string bytes;
        Batch       b;
        if (!readAll(bdir / *f.name, bytes) ||
            parseBatch(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), b) !=
                BatchError::None) {
            std::cout << "[sleepbridge] " << sender_ << " banked file unreadable when read again, "
                      << "its records are missing from the rebuild: " << *f.name << std::endl;
            continue;
        }
        for (size_t i = 0; i < b.records.size(); i++) {
            const auto seq = static_cast<int64_t>(b.first_sequence + i);
            if (seq < f.first || seq < lo) continue;
            if (seq > f.last || seq > hi) break;
            const auto m = modes_.upper_bound(seq);
            const auto mode = m == modes_.begin() ? addressing::Mode::Unknown : std::prev(m)->second;
            uint32_t lba = 0;
            if (!addressing::toBlock(mode, b.records[i].lba, lba)) continue;   // refused then too
            record(static_cast<uint64_t>(seq), lba, b.records[i].data, b.reads);
        }
    }
}

bool RebuildWorker::feedBatchFile(const std::string& path, const std::string& name, StepReport& r) {
    std::string bytes;
    Batch       b;
    if (!readAll(path, bytes) ||
        parseBatch(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), b) !=
            BatchError::None ||
        b.records.empty()) {
        ++r.unreadable;
        std::cout << "[sleepbridge] " << sender_ << " banked file unreadable, skipped: " << path
                  << std::endl;
        return true;
    }
    const std::string* const kept = &*fed_files_.insert(name).first;
    bool any = false;
    for (size_t i = 0; i < b.records.size(); i++) {
        const auto seq = static_cast<int64_t>(b.first_sequence + i);
        if (fed_through_ && seq <= *fed_through_) {
            ++r.records_skipped;
            continue;
        }
        const uint32_t addr = b.records[i].lba;
        const uint8_t* data = b.records[i].data;
        // cpapdash-coyote SDD-019 D1 b: while the mount is unknown, its boot
        // sector at address 0 gives the volume's end, and an address past that
        // end that is a multiple of 512 makes the mount byte. Nothing else does.
        if (mode_ == addressing::Mode::Unknown) {
            if (addr == 0) {
                if (const uint64_t end = addressing::volumeEndOf(data)) volume_end_ = end;
            } else if (addressing::pastEnd(volume_end_, addr)) {
                mode_            = addressing::Mode::Byte;
                proved_[mount_at_] = addressing::Mode::Byte;
                saveAddressing();
                std::cout << "[sleepbridge] " << sender_ << " mount at seq " << mount_at_
                          << " is byte-addressed: record " << seq << " at address " << addr
                          << " is past the volume's " << volume_end_ << " sectors" << std::endl;
                if (mount_records_ > 0) {
                    // SDD-019 D3: its records already went in as blocks; a fresh
                    // rebuild reads the bank again, this mount divided from its start.
                    r.readdress = true;
                    return false;
                }
            }
        }
        // SDD-019 D2: the one place an address becomes the block it names. A
        // refused record is never fed, and never rounded.
        uint32_t lba = 0;
        if (!addressing::toBlock(mode_, addr, lba)) {
            ++refused_;
            std::cout << "[sleepbridge] " << sender_ << " REFUSED seq=" << seq << " address " << addr
                      << ": not a multiple of 512 on a byte-addressed card" << std::endl;
            fed_through_ = seq;
            continue;
        }
        // SDD-061: the card read, just before the first record past its place.
        while (readDue(seq)) applyLearned(seq, r);
        if (!any) fed_.push_back({seq, seq, kept});
        any = true;
        fed_.back().last = seq;
        if (mount_records_ == 0) modes_[seq] = mode_;
        rebuilder_->record(static_cast<uint64_t>(seq), lba, data, b.reads);
        fed_through_ = seq;
        ++mount_records_;
        ++r.records_fed;
        if (!pending_forgets_.empty()) applyForgetsThrough(seq);
    }
    ++r.batches_fed;
    return true;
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
                startMount(it.at, &*card);   // cpapdash-coyote SDD-019
                ++r.cards_fed;
            } else {
                ++r.unreadable;
            }
        } else if (!feedBatchFile(it.path, it.name, r)) {
            // SDD-019 D3: stopped for a readdress; the service starts over.
            r.addressing      = addressing::name(mode_);
            r.refused_records = refused_;
            return r;
        }
        fed_files_.insert(it.name);
    }
    r.addressing      = addressing::name(mode_);
    r.refused_records = refused_;

    // SDD-061: a card read whose place every banked record has reached is the
    // newest thing this bridge holds. It applies now, at the next sequence
    // after its place, ahead of any record still to come, instead of waiting
    // for the bridge's next batch.
    bool read_now = false;
    while (!pending_reads_.empty() && fed_through_.value_or(0) >= pending_reads_.front().after) {
        applyLearned(pending_reads_.front().after + 1, r);
        read_now = true;
    }

    // A forget saved at the bridge's mark applies once everything up to that
    // mark is fed (a fresh rebuild after the Forget button, or a replay).
    bool forgot_now = false;
    if (!pending_forgets_.empty() && fed_through_ && *fed_through_ >= pending_forgets_.front().after) {
        applyForgetsThrough(*fed_through_);
        forgot_now = true;
    }

    if (items.empty() && !force && !read_now && !forgot_now) return r;

    giveStrBase();
    const RebuildLook look = rebuilder_->look();
    if (look.base_merge != base_merge_said_) {
        base_merge_said_ = look.base_merge;
        if (!look.base_merge.empty())
            std::cout << "[sleepbridge] " << sender_ << " STR.edf from its whole copy and the "
                      << "sectors captured: " << look.base_merge << std::endl;
    }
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
    // The pieces are on disk; the file they replace goes after them. Never a
    // path written in this step: a piece that keeps the file's name IS the
    // file now.
    const std::set<std::string> written_now(r.written_paths.begin(), r.written_paths.end());
    for (const auto& p : replaced) {
        if (written_now.count(p)) continue;
        std::error_code rec;
        if (fs::remove(root / fs::path(p), rec)) ++r.removed;
    }

    // SDD-097: the files written in pieces, kept in batches/cut.json so a
    // person and the diagnostics file see which records are missing. A piece
    // the rebuild no longer names (the bad run changed, or the file is whole
    // again because a card read brought its sector) is removed: its records
    // are in another file now.
    if (!cut_loaded_) {
        cut_loaded_ = true;
        std::ifstream in(bdir / kCutFile);
        Json::Value was;
        Json::CharReaderBuilder rb;
        std::string errs;
        if (in && Json::parseFromStream(rb, in, &was, &errs) && was.isArray())
            for (const auto& c : was) {
                if (c["path"].isString()) cut_counts_[c["path"].asString()] = c["cut_records"].asUInt64();
                for (const auto& p : c["pieces"])
                    if (p.isString() && p.asString() != c["path"].asString() &&
                        safeCardPath(p.asString()))
                        cut_pieces_.insert(p.asString());
            }
    }
    Json::Value cut(Json::arrayValue);
    std::set<std::string> pieces_now;
    for (const auto& c : look.cut) {
        Json::Value v(Json::objectValue), pieces(Json::arrayValue);
        v["path"]        = c.path;
        v["cut_records"] = static_cast<Json::UInt64>(c.cut_records);
        for (const auto& p : c.pieces) {
            pieces.append(p);
            if (p != c.path && safeCardPath(p)) pieces_now.insert(p);
        }
        v["pieces"] = pieces;
        // Where in the file, and when: a record's place is its time.
        Json::Value gaps(Json::arrayValue);
        for (const auto& [first, count] : c.gaps) {
            Json::Value g(Json::objectValue);
            g["first_record"] = static_cast<Json::UInt64>(first);
            g["records"]      = static_cast<Json::UInt64>(count);
            g["from_second"]  = static_cast<Json::UInt64>(
                static_cast<double>(first) * c.record_seconds);
            g["seconds"]      = static_cast<Json::UInt64>(
                static_cast<double>(count) * c.record_seconds);
            gaps.append(g);
        }
        v["gaps"] = gaps;
        cut.append(v);
    }
    r.cut_files = look.cut.size();
    // Which of them lost a record at THIS step: what the bridge is asked
    // about while its own log still holds that minute.
    std::map<std::string, uint64_t> counts_now;
    for (const auto& c : look.cut) {
        counts_now[c.path] = c.cut_records;
        const auto before = cut_counts_.find(c.path);
        if (!r.catch_up && (before == cut_counts_.end() || c.cut_records > before->second))
            r.new_gaps.push_back(c.path + ": " + std::to_string(c.cut_records) + " record(s)");
    }
    cut_counts_ = std::move(counts_now);
    for (const auto& p : cut_pieces_) {
        if (pieces_now.count(p) || written_now.count(p)) continue;
        std::error_code rec;
        if (fs::remove(root / fs::path(p), rec)) {
            ++r.removed;
            std::cout << "[sleepbridge] " << sender_ << " " << p
                      << " removed: its records are in another file now" << std::endl;
        }
    }
    cut_pieces_ = std::move(pieces_now);

    Json::Value held(Json::arrayValue);
    for (const auto& h : look.held) {
        Json::Value v(Json::objectValue);
        v["path"]            = h.path;
        v["size"]            = static_cast<Json::UInt64>(h.size);
        v["missing_sectors"] = static_cast<Json::UInt64>(h.missing_sectors);
        held.append(v);
        r.held_list.push_back(h.path + " (" + std::to_string(h.missing_sectors) +
                              " sector(s) missing of " + std::to_string(h.size) + " bytes)");
    }
    Json::StreamWriterBuilder wb;
    wb["indentation"] = " ";
    const std::string held_text = Json::writeString(wb, held);
    std::string err;
    if (held_text != held_json_ &&
        durableWrite((bdir / "held.json").string(), held_text.data(), held_text.size(), &err))
        held_json_ = held_text;
    const std::string cut_text = Json::writeString(wb, cut);
    if (cut_text != cut_json_ && (!cut.empty() || !cut_json_.empty() || fs::exists(bdir / kCutFile)) &&
        durableWrite((bdir / kCutFile).string(), cut_text.data(), cut_text.size(), &err))
        cut_json_ = cut_text;

    // platform SDD-074 D6: the cards this bridge has seen, for Settings and
    // for a card read's upload, rewritten when the list changes.
    Json::Value cards(Json::arrayValue);
    for (const auto& c : look.cards) {
        Json::Value v(Json::objectValue);
        v["sectors_per_cluster"] = c.sectors_per_cluster;
        v["data_begin_lba"]      = c.data_begin_lba;
        v["volume_serial"]       = c.volume_serial;
        v["in_use"]              = c.in_use;
        v["last_seq"]            = static_cast<Json::UInt64>(c.last_seq);
        cards.append(v);
    }
    const std::string cards_text = Json::writeString(wb, cards);
    if (cards_text != cards_json_ &&
        durableWrite((bdir / kCardsFile).string(), cards_text.data(), cards_text.size(), &err))
        cards_json_ = cards_text;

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
