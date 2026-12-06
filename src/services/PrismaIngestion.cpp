#include "services/PrismaIngestion.h"
#include "utils/MachineZone.h"
#include "utils/TimeCompat.h"
#include "miniz.h"
#include <atomic>
#include <cctype>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <filesystem>
#include <iostream>
#include <regex>
#include <algorithm>
#include <set>
#include <map>
#include <optional>

namespace hms_cpap {

namespace fs = std::filesystem;

// Turn one event/signal pair into a session record (shared by both the legacy
// events//signals layout and the newer combined SMART-max layout). Returns
// nullopt when the night is older than last_session_start (already ingested).
static std::optional<PrismaSessionFile> buildSessionFile(
    const std::string& date, int seq,
    const std::string& event_path, const std::string& signal_path,
    std::optional<std::chrono::system_clock::time_point> last_session_start)
{
    PrismaSessionFile sf;
    sf.date_folder = date;
    sf.sequence_number = seq;
    sf.event_path = event_path;
    sf.signal_path = signal_path;

    cpapdash::parser::EDFFile edf;
    if (edf.open(signal_path)) sf.session_start = edf.getStartTime();

    if (sf.session_start == std::chrono::system_clock::time_point{}) {
        std::tm tm{};
        tm.tm_year = std::stoi(date.substr(0, 4)) - 1900;
        tm.tm_mon  = std::stoi(date.substr(4, 2)) - 1;
        tm.tm_mday = std::stoi(date.substr(6, 2));
        sf.session_start = wall::point(wall::labelOf(tm));   // a label (SDD-074 D4)
    }

    if (last_session_start && sf.session_start <= *last_session_start)
        return std::nullopt;
    return sf;
}

namespace {

// A folder per instance: two readers (a card upload tries several folders, a
// collector and an upload can run together) used to extract into the same
// <tmp>/prisma_cache and read each other's card.
std::string newCacheDir() {
    static std::atomic<unsigned long long> next{0};
#ifdef _WIN32
    const unsigned long long pid = static_cast<unsigned long long>(_getpid());
#else
    const unsigned long long pid = static_cast<unsigned long long>(::getpid());
#endif
    return (fs::temp_directory_path() /
            ("prisma_cache_" + std::to_string(pid) + "_" + std::to_string(next.fetch_add(1))))
        .string();
}

}  // namespace

PrismaIngestion::PrismaIngestion(const std::string& data_dir)
    : data_dir_(data_dir), therapy_dir_(data_dir), config_dir_(data_dir), cache_dir_(newCacheDir()) {}

PrismaIngestion::~PrismaIngestion() {
    std::error_code ec;
    fs::remove_all(cache_dir_, ec);
}

bool PrismaIngestion::waitingForTherapy() const {
    std::error_code ec;
    return fs::is_regular_file(fs::path(data_dir_) / "config.pcfg", ec) &&
           !fs::exists(fs::path(data_dir_) / "therapy.pdat", ec);
}

bool PrismaIngestion::extractIfChanged(const fs::path& zip, const std::string& dest, Extracted& seen,
                                       const char* name) {
    std::error_code ec;
    const auto mtime = fs::last_write_time(zip, ec);
    if (ec) return false;
    const auto size = fs::file_size(zip, ec);
    if (ec) return false;
    // Unchanged in both: what was extracted is still the card's.
    if (seen.done && seen.mtime == mtime && seen.size == size && fs::is_directory(dest, ec)) return true;

    const bool have_last = seen.done && fs::is_directory(dest, ec);
    // The same container that would not open last time: nothing new to try.
    if (seen.refused && seen.refused_mtime == mtime && seen.refused_size == size) return have_last;

    std::cout << "PrismaIngestion: extracting " << name << (seen.done ? " (changed on the card)" : "")
              << "..." << std::endl;
    // Into a folder beside the working copy, swapped in only once the
    // container opened (#180): a torn container used to empty the working
    // copy first, and every night it held went with it.
    const std::string fresh = dest + ".new";
    fs::remove_all(fresh, ec);
    fs::create_directories(fresh, ec);
    if (!extractZip(zip.string(), fresh)) {
        fs::remove_all(fresh, ec);
        seen.refused = true;
        seen.refused_mtime = mtime;
        seen.refused_size = size;
        if (have_last)
            std::cerr << "PrismaIngestion: " << name << " kept as last extracted, until the card's copy changes"
                      << std::endl;
        return have_last;
    }
    fs::remove_all(dest, ec);
    fs::rename(fresh, dest, ec);
    if (ec) {
        std::cerr << "PrismaIngestion: cannot put the extracted " << name << " in place: " << ec.message()
                  << std::endl;
        seen.done = false;
        return false;
    }
    seen.refused = false;
    seen.done = true;
    seen.mtime = mtime;
    seen.size = size;
    return true;
}

std::optional<std::string> PrismaIngestion::safeZipEntryName(const std::string& raw) {
    std::string name = raw;
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.empty() || name.front() == '/') return std::nullopt;
    if (name.size() >= 2 && name[1] == ':') return std::nullopt;   // C:...
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find('/', start);
        if (end == std::string::npos) end = name.size();
        if (name.compare(start, end - start, "..") == 0 && end - start == 2)
            return std::nullopt;
        start = end + 1;
    }
    return name;
}

bool PrismaIngestion::extractZip(const std::string& zip_path, const std::string& dest_dir) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0)) {
        // miniz's own reason (#180): "failed finding central directory" is a
        // container cut short or torn, "not a ZIP archive" is another file.
        std::cerr << "PrismaIngestion: cannot open ZIP: " << zip_path << " ("
                  << mz_zip_get_error_string(mz_zip_get_last_error(&zip)) << ")" << std::endl;
        return false;
    }

    int num_files = static_cast<int>(mz_zip_reader_get_num_files(&zip));
    int damaged = 0;
    for (int i = 0; i < num_files; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) continue;

        const auto name = safeZipEntryName(stat.m_filename);
        if (!name) {
            std::cerr << "PrismaIngestion: skipped zip entry outside the archive root: "
                      << stat.m_filename << std::endl;
            continue;
        }
        fs::path dest = fs::path(dest_dir) / fs::path(*name).make_preferred();

        // A Compress-Archive directory entry ends in '\' and carries no
        // directory attribute, so miniz alone would call it a file.
        if (name->back() == '/' || mz_zip_reader_is_file_a_directory(&zip, i)) {
            fs::create_directories(dest);
            continue;
        }

        fs::create_directories(dest.parent_path());
        if (!mz_zip_reader_extract_to_file(&zip, i, dest.string().c_str(), 0)) {
            ++damaged;
            std::error_code rec;
            fs::remove(dest, rec);   // never a file cut short among the good ones
        }
    }
    if (damaged > 0)
        std::cerr << "PrismaIngestion: " << damaged << " of " << num_files << " entries of " << zip_path
                  << " would not extract (" << mz_zip_get_error_string(mz_zip_get_last_error(&zip))
                  << "); the rest is used" << std::endl;

    mz_zip_reader_end(&zip);
    return true;
}

bool PrismaIngestion::detectAndExtractZips() {
    fs::path therapy_zip = fs::path(data_dir_) / "therapy.pdat";
    fs::path config_zip = fs::path(data_dir_) / "config.pcfg";

    if (!fs::exists(therapy_zip) && !fs::exists(config_zip))
        return false;

    is_zip_mode_ = true;

    // Extracted again whenever the container's mtime or size moved: a Sleep
    // Bridge rewrites therapy.pdat as the machine adds a night, and a config
    // changed on the machine rewrites config.pcfg. The folders the tree was
    // found in stay where they are, so an initialised reader keeps its root.
    if (fs::exists(therapy_zip)) {
        const std::string therapy_cache = cache_dir_ + "/therapy";
        if (!extractIfChanged(therapy_zip, therapy_cache, therapy_extracted_, "therapy.pdat")) return false;
        if (!initialized_) therapy_dir_ = therapy_cache;
    }

    if (fs::exists(config_zip)) {
        const std::string config_cache = cache_dir_ + "/config";
        if (!extractIfChanged(config_zip, config_cache, config_extracted_, "config.pcfg")) return false;
        config_dir_ = config_cache;
    }

    return true;
}

bool PrismaIngestion::findTherapyRoot(const std::string& base) {
    auto tryPath = [this](const std::string& path) -> bool {
        if (fs::is_directory(path + "/events") && fs::is_directory(path + "/signals")) {
            therapy_dir_ = path;
            return true;
        }
        return false;
    };

    if (tryPath(base)) return true;

    for (const auto& suffix : {
        "/mnt/flash/data/therapy",
        "/data/therapy",
        "/therapy"
    }) {
        if (tryPath(base + suffix)) return true;
    }
    return false;
}

bool PrismaIngestion::initialize() {
    if (initialized_) return true;

    // Try ZIP mode first (Prisma Line: therapy.pdat + config.pcfg)
    detectAndExtractZips();

    // Find the events/ + signals/ tree (works for both ZIP-extracted and raw dirs)
    if (findTherapyRoot(therapy_dir_) || findTherapyRoot(data_dir_)) {
        std::cout << "PrismaIngestion: " << (is_zip_mode_ ? "ZIP" : "raw directory")
                  << " mode, therapy at " << therapy_dir_ << std::endl;
    } else if (findCombinedRoot(therapy_dir_) || findCombinedRoot(data_dir_)) {
        // Newer firmware (SMART max): <serial>/<date>/<NNNN>/{event,signal,tc}
        combined_layout_ = true;
        std::cout << "PrismaIngestion: combined-layout mode, root at "
                  << combined_root_ << std::endl;
    } else if (waitingForTherapy()) {
        // Not a broken card: a Line card's therapy.pdat lands after its
        // config.pcfg (a Sleep Bridge writes it once it is whole).
        std::cout << "PrismaIngestion: config.pcfg found, no therapy.pdat yet; the card's nights "
                     "arrive once therapy.pdat is complete" << std::endl;
        return false;
    } else {
        std::cerr << "PrismaIngestion: no events/signals or combined date tree found in "
                  << data_dir_ << std::endl;
        return false;
    }

    initialized_ = true;
    return true;
}

// Detect the combined SMART-max layout: a directory that directly holds 8-digit
// date folders, each containing one or more session subfolders with
// signal_*.wmedf files inside. `base` may be the date-tree root itself or its
// parent (the SD root with a <serial>/ folder in between).
bool PrismaIngestion::findCombinedRoot(const std::string& base) {
    if (!fs::is_directory(base)) return false;
    std::error_code ec;

    auto looksCombined = [](const std::string& root) -> bool {
        std::error_code e;
        for (const auto& d : fs::directory_iterator(root, e)) {
            if (!d.is_directory()) continue;
            std::string name = d.path().filename().string();
            if (name.size() != 8 || !std::all_of(name.begin(), name.end(), ::isdigit))
                continue;
            for (const auto& sub : fs::directory_iterator(d.path(), e)) {
                if (!sub.is_directory()) continue;
                for (const auto& f : fs::directory_iterator(sub.path(), e)) {
                    std::string fn = f.path().filename().string();
                    if (fn.rfind("signal_", 0) == 0 &&
                        fn.find(".wmedf") != std::string::npos)
                        return true;
                }
            }
        }
        return false;
    };

    if (looksCombined(base)) { combined_root_ = base; return true; }

    for (const auto& child : fs::directory_iterator(base, ec)) {
        if (child.is_directory() && looksCombined(child.path().string())) {
            combined_root_ = child.path().string();
            return true;
        }
    }
    return false;
}

std::string PrismaIngestion::deviceXmlPath() const {
    for (const auto& base : {config_dir_, data_dir_}) {
        for (const auto& suffix : {
            "/mnt/flash/conf/device.xml",
            "/conf/device.xml",
            "/device.xml"
        }) {
            std::string path = base + suffix;
            if (fs::exists(path)) return path;
        }
    }
    return "";
}

std::vector<PrismaSessionFile> PrismaIngestion::discoverSessions(
    std::optional<std::chrono::system_clock::time_point> last_session_start)
{
    std::vector<PrismaSessionFile> sessions;

    if (!initialized_ && !initialize()) return sessions;
    // A Line card's containers, extracted again when they changed.
    if (is_zip_mode_ && !detectAndExtractZips()) return sessions;

    std::string last_date;
    if (last_session_start) {
        const std::tm tm = wall::fieldsOf(wall::seconds(*last_session_start));   // a label (SDD-074 D4)
        char buf[9];
        std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
        last_date = buf;
    }

    if (combined_layout_)
        return discoverCombined(last_date, last_session_start);

    std::string events_dir = therapy_dir_ + "/events";
    std::string signals_dir = therapy_dir_ + "/signals";

    if (!fs::is_directory(events_dir) || !fs::is_directory(signals_dir)) {
        std::cerr << "PrismaIngestion: events/ or signals/ not found in "
                  << therapy_dir_ << std::endl;
        return sessions;
    }

    std::regex seq_re(R"((?:event|signal)_(\d+)\.\w+)");

    std::set<std::string> date_folders;
    for (const auto& entry : fs::directory_iterator(events_dir)) {
        if (!entry.is_directory()) continue;
        std::string name = entry.path().filename().string();
        if (name.size() == 8 && std::all_of(name.begin(), name.end(), ::isdigit)) {
            if (last_date.empty() || name >= last_date)
                date_folders.insert(name);
        }
    }

    for (const auto& date : date_folders) {
        std::string evt_dir = events_dir + "/" + date;
        std::string sig_dir = signals_dir + "/" + date;

        if (!fs::is_directory(sig_dir)) continue;

        std::map<int, std::pair<std::string, std::string>> pairs;

        for (const auto& entry : fs::directory_iterator(evt_dir)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            std::smatch m;
            if (std::regex_match(name, m, seq_re)) {
                int seq = std::stoi(m[1].str());
                pairs[seq].first = entry.path().string();
            }
        }

        for (const auto& entry : fs::directory_iterator(sig_dir)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            std::smatch m;
            if (std::regex_match(name, m, seq_re)) {
                int seq = std::stoi(m[1].str());
                pairs[seq].second = entry.path().string();
            }
        }

        for (const auto& [seq, files] : pairs) {
            if (files.second.empty()) continue;
            if (auto sf = buildSessionFile(date, seq, files.first, files.second,
                                           last_session_start))
                sessions.push_back(std::move(*sf));
        }
    }

    std::sort(sessions.begin(), sessions.end(),
              [](const PrismaSessionFile& a, const PrismaSessionFile& b) {
                  return a.session_start < b.session_start;
              });

    return sessions;
}

// Combined SMART-max layout: <combined_root_>/<YYYYMMDD>/<NNNN>/{event_*.xml,
// signal_*.wmedf}. Event and signal share a sequence number within the same
// session subfolder; a date may have more than one subfolder.
std::vector<PrismaSessionFile> PrismaIngestion::discoverCombined(
    const std::string& last_date,
    std::optional<std::chrono::system_clock::time_point> last_session_start)
{
    std::vector<PrismaSessionFile> sessions;
    std::regex seq_re(R"((?:event|signal)_(\d+)\.\w+)");
    std::error_code ec;

    std::set<std::string> date_folders;
    for (const auto& entry : fs::directory_iterator(combined_root_, ec)) {
        if (!entry.is_directory()) continue;
        std::string name = entry.path().filename().string();
        if (name.size() == 8 && std::all_of(name.begin(), name.end(), ::isdigit)) {
            if (last_date.empty() || name >= last_date)
                date_folders.insert(name);
        }
    }

    for (const auto& date : date_folders) {
        for (const auto& sub : fs::directory_iterator(combined_root_ + "/" + date, ec)) {
            if (!sub.is_directory()) continue;

            std::map<int, std::pair<std::string, std::string>> pairs;
            for (const auto& f : fs::directory_iterator(sub.path(), ec)) {
                if (!f.is_regular_file()) continue;
                std::string name = f.path().filename().string();
                std::smatch m;
                if (!std::regex_match(name, m, seq_re)) continue;
                int seq = std::stoi(m[1].str());
                if (name.rfind("event_", 0) == 0) pairs[seq].first = f.path().string();
                else                              pairs[seq].second = f.path().string();
            }

            for (const auto& [seq, files] : pairs) {
                if (files.second.empty()) continue;
                if (auto sf = buildSessionFile(date, seq, files.first, files.second,
                                               last_session_start))
                    sessions.push_back(std::move(*sf));
            }
        }
    }

    std::sort(sessions.begin(), sessions.end(),
              [](const PrismaSessionFile& a, const PrismaSessionFile& b) {
                  return a.session_start < b.session_start;
              });

    return sessions;
}

std::string PrismaIngestion::stageSession(const PrismaSessionFile& session) {
    std::string staged_dir = (fs::temp_directory_path() / "prisma_staged" /
        (session.date_folder + "_" + std::to_string(session.sequence_number))).string();

    fs::create_directories(staged_dir);

    for (const auto& entry : fs::directory_iterator(staged_dir))
        fs::remove(entry.path());

    if (!session.event_path.empty() && fs::exists(session.event_path)) {
        fs::copy_file(session.event_path,
                      fs::path(staged_dir) / fs::path(session.event_path).filename(),
                      fs::copy_options::overwrite_existing);
    }
    if (fs::exists(session.signal_path)) {
        fs::copy_file(session.signal_path,
                      fs::path(staged_dir) / fs::path(session.signal_path).filename(),
                      fs::copy_options::overwrite_existing);
    }

    std::string dev_xml = deviceXmlPath();
    if (!dev_xml.empty()) {
        fs::copy_file(dev_xml, fs::path(staged_dir) / "device.xml",
                      fs::copy_options::overwrite_existing);
    }

    // SDD-086 P11: a SMART max keeps its configuration at the card root.
    std::error_code ec;
    const fs::path pscfg = fs::path(cardRoot()) / "config.pscfg";
    if (fs::is_regular_file(pscfg, ec))
        fs::copy_file(pscfg, fs::path(staged_dir) / "config.pscfg", fs::copy_options::overwrite_existing, ec);

    return staged_dir;
}

std::string PrismaIngestion::treeSerial() const {
    if (!combined_layout_ || combined_root_.empty()) return "";
    const std::string name = fs::path(combined_root_).filename().string();
    if (name.size() != 10 || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
        return "";
    return name;
}

void PrismaIngestion::nameMachine(CPAPSession& session) const {
    if (!session.serial_number.empty()) return;   // device.xml named it
    session.serial_number = treeSerial();
}

std::string PrismaIngestion::cardRoot() const {
    if (!treeSerial().empty()) return fs::path(combined_root_).parent_path().string();
    return data_dir_;
}

} // namespace hms_cpap
