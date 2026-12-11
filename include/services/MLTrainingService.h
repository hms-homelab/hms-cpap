#pragma once

#include "ml/RandomForest.h"
#include "ml/StandardScaler.h"
#include "ml/FeatureEngine.h"
#include "ml/CrossValidator.h"
#include "database/IDatabase.h"

#include <json/json.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Forward declare to avoid including full MQTT headers
namespace hms { class MqttClient; }

namespace hms_cpap {

class MLTrainingService {
public:
    struct Config {
        bool enabled = false;
        std::string schedule = "weekly";
        std::string model_dir;
        int min_days = 30;
        int max_training_days = 0;  // 0 = all data
        std::string device_id;
    };

    struct ModelMetrics {
        std::string name;
        double primary_metric = 0;    // R2 or accuracy
        double secondary_metric = 0;  // MAE or F1
        int samples_used = 0;
    };

    struct TrainingResult {
        bool success = false;
        std::string timestamp;
        std::string error;
        std::vector<ModelMetrics> models;
        /// Issue #215: not a failure but a wait: fewer therapy days than
        /// min_days. days_available is how many there were.
        bool insufficient_data = false;
        int  days_available = 0;
    };

    /// Issue #215: whether the schedule asks for a training run now. Pure, so
    /// it is tested without a worker thread.
    ///   - waiting_days >= 0: the last run lacked data (it saw that many days);
    ///     run again only once days_now reaches min_days, not every minute.
    ///   - never attempted and no models on disk: run.
    ///   - otherwise: run once the schedule's interval has passed since the
    ///     last attempt, successful or not, so a failure is not retried every
    ///     minute either.
    /// A manual "train" is not decided here: it always runs.
    static bool trainingDue(int waiting_days, int days_now, int min_days, bool ever_attempted,
                            bool models_loaded, std::chrono::system_clock::duration since_last_attempt,
                            std::chrono::hours interval);

    struct Predictions {
        double predicted_ahi = 0;
        double predicted_hours = 0;
        double leak_risk_pct = 0;
        std::string anomaly_class = "NORMAL";
    };

    MLTrainingService(Config config,
                      std::shared_ptr<IDatabase> db,
                      std::shared_ptr<hms::MqttClient> mqtt);
    ~MLTrainingService();

    void start();
    void stop();

    void triggerTraining();
    TrainingResult getLastResult() const;
    Json::Value getStatus() const;

    // Run prediction on latest data
    Predictions predictLatest();

private:
    Config config_;
    std::shared_ptr<IDatabase> db_;
    std::shared_ptr<hms::MqttClient> mqtt_;

    std::thread worker_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> train_requested_{false};
    // Wakes the worker the moment training is requested or the service stops,
    // instead of leaving it asleep until its next 60-second check.
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;

    void requestTraining();

    // Models
    ml::RandomForest ahi_model_, mask_model_, compliance_model_, anomaly_model_;
    ml::StandardScaler ahi_scaler_, mask_scaler_, compliance_scaler_, anomaly_scaler_;
    std::vector<std::string> ahi_features_, mask_features_, compliance_features_, anomaly_features_;
    bool models_loaded_ = false;
    mutable std::mutex models_mutex_;

    TrainingResult last_result_;
    Predictions last_predictions_;
    mutable std::mutex result_mutex_;
    std::chrono::system_clock::time_point last_train_time_;
    /// Issue #215: when the last run was tried, whatever came of it.
    std::chrono::system_clock::time_point last_attempt_time_;
    /// Issue #215: -1, or the therapy days the last run saw when it lacked data.
    std::atomic<int> waiting_days_{-1};

    void runLoop();
    bool shouldTrainNow() const;
    std::vector<ml::DailyRecord> loadTrainingData();
    /// The rows loadTrainingData would read, counted (one cheap query).
    int countTrainingDays() const;
    /// The WHERE clause loadTrainingData and countTrainingDays share.
    std::string trainingDaysWhere() const;
    TrainingResult runTrainingPipeline();
    void saveModels();
    bool loadModels();
    void subscribeToCommands();

    // MQTT publishing
    void publishTrainingStatus(const std::string& status);
    void publishPredictions(const Predictions& preds);

    // Helpers
    std::string modelPath(const std::string& name) const;
    static std::string currentTimestamp();
};

}  // namespace hms_cpap
