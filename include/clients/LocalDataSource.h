#pragma once
//
// SDD-040: the local card root, behind the same interface every other transport
// answers.
//
// IDataSource was already the seam (EzShareClient), but
// nothing implemented it for a folder, so the burst grew a second branch that
// read the filesystem directly. Every local defect this month came out of that
// split: a night that never closed (SDD-037), history that was never scanned
// (SDD-038), a night_state with no ledger behind it. This is the half that lets
// the branch be deleted.
//
#include "clients/EzShareClient.h"   // EzShareFileEntry
#include "clients/IDataSource.h"

#include <string>
#include <system_error>
#include <vector>

namespace hms_cpap {

/**
 * A card root on disk: DATALOG/<YYYYMMDD>/ with the root files beside it.
 *
 * The "downloads" are reads, and that is the point of filesAreInPlace(): with a
 * local folder the files are ALREADY where the archive would put them, so the
 * cycle skips staging, archiving and the residual walk instead of copying a
 * user's card onto itself (SDD-037 D3, SDD-040 D1: "local is already a copy", "would
 * not need to walk on residual since is there already").
 */
class LocalDataSource : public IDataSource {
public:
    explicit LocalDataSource(std::string card_root);

    /// A seek in a file, not a request over WiFi.
    bool supportsRange() const override { return true; }

    /// SDD-040: these files are already at the archive's own path, so the cycle
    /// must not stage, mirror or sweep them. Every other transport says false.
    bool filesAreInPlace() const override { return true; }

    /// The card root, so the cycle can parse in place rather than from a copy.
    std::string rootPath() const override { return card_root_; }

    std::string sourceName() const override { return "the local folder"; }

    /// Issue #95: false for a Sleep Bridge's folder (<data>/sleepbridge/<bridge>/,
    /// known by the batches/ the bridge banks beside the card files): hms-cpap
    /// wrote those files, so their stamps are this computer's write times. Issue
    /// #269: the same for the folder of an AirSense 11 read over Bluetooth
    /// (<data>/as11/<serial>/), whose open files are rewritten all night.
    bool stampsAreTheMachines() const override {
        return !isBridgeFolder(card_root_) && !isAirSense11Folder(card_root_);
    }

    /// Issue #269: that folder did teach the clock, through 9.2.2.
    bool taughtTheClockBefore() const override { return isAirSense11Folder(card_root_); }

    /// A Sleep Bridge's card folder: its batches/ directory is there.
    static bool isBridgeFolder(const std::string& card_root);

    /// An AirSense 11's folder as hms-cpap writes it: stream/ or AS11/ beside
    /// DATALOG/, which no card has.
    static bool isAirSense11Folder(const std::string& card_root);

    /// How long an EDF's records run, in seconds: its record layout from the
    /// header, its record count from the file's size. -1 when the file is not
    /// an EDF that can be read that way.
    static long long edfContentSeconds(const std::string& path);

    std::vector<std::string> listDateFolders() override;
    std::vector<EzShareFileEntry> listFiles(const std::string& date_folder) override;
    std::vector<EzShareFileEntry> listDir(const std::string& card_path) override;

    /// The regular files of one directory as a listing (size in KB, the file's
    /// modification time as the card's stamp), sorted by name. What listFiles
    /// returns for a date folder, for any directory: the reparse groups a
    /// folder through this, so a local folder groups the same either way.
    /// [ec] is set when the directory could not be read, or not to the end.
    static std::vector<EzShareFileEntry> listFolder(const std::string& dir, std::error_code& ec);

    bool downloadByPath(const std::string& card_rel_path,
                        const std::string& local_path) override;
    bool downloadFile(const std::string& date_folder,
                      const std::string& filename,
                      const std::string& local_path) override;
    bool downloadFileRange(const std::string& date_folder,
                           const std::string& filename,
                           const std::string& local_path,
                           size_t start_byte,
                           size_t& bytes_downloaded) override;
    bool downloadRootFile(const std::string& filename,
                          const std::string& local_path) override;

private:
    /// The DATALOG directory under the card root (SDD-010: the root is the card,
    /// the nights live under its DATALOG).
    std::string datalogDir() const;

    std::string card_root_;
};

}  // namespace hms_cpap
