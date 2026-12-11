// SDD-098 4.1, 4.3: see AppleHealthIntake.h.
#include "services/AppleHealthIntake.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <cctype>

#include "services/AppleHealthReader.h"
#include "services/WatchStore.h"

namespace hms_cpap::apple_health {

std::string makeToken() {
    unsigned char raw[32];
    if (RAND_bytes(raw, sizeof raw) != 1) return {};
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof raw * 2);
    for (const unsigned char c : raw) {
        out.push_back(hex[c >> 4]);
        out.push_back(hex[c & 0xF]);
    }
    return out;
}

bool bearerMatches(const std::string& authorization, const std::string& token) {
    static const std::string kBearer = "Bearer ";
    if (token.empty()) return false;
    // The person handles the token alone; "Bearer" is ours to deal with. So
    // the header is taken with the word, without it, or with it twice (a
    // sender that adds it to a value that already had it), and with a space
    // or a line break around a token pasted by hand.
    std::string sent = authorization;
    const auto trim = [&sent] {
        while (!sent.empty() && (sent.back() == ' ' || sent.back() == '\n' || sent.back() == '\r' || sent.back() == '\t'))
            sent.pop_back();
        while (!sent.empty() && sent.front() == ' ') sent.erase(sent.begin());
    };
    trim();
    for (int i = 0; i < 2 && sent.rfind(kBearer, 0) == 0; ++i) {
        sent.erase(0, kBearer.size());
        trim();
    }
    if (sent.size() != token.size()) return false;
    return CRYPTO_memcmp(sent.data(), token.data(), token.size()) == 0;
}

namespace {

/// Percent-encoding for a query value: everything but A-Z a-z 0-9 - _ . ~.
std::string percentEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 0xF]; }
    }
    return out;
}

}  // namespace

std::string connectLink(const std::string& address, const std::string& token) {
    return "shortcuts://run-shortcut?name=" + percentEncode(kShortcutName) + "&input=text&text=" +
           percentEncode(address + "\n" + token);
}

std::string phonePage(const std::string& token) {
    // A token is 64 hex characters; anything else is not put in a page.
    bool plain = !token.empty();
    for (const char c : token)
        if (!std::isxdigit(static_cast<unsigned char>(c))) plain = false;
    std::string page = R"(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>hms-cpap: Apple Watch</title>
<style>
  :root { color-scheme: dark; }
  body { margin: 0; padding: 24px 16px; background: #12131f; color: #e0e0e0;
         font: 17px/1.45 -apple-system, system-ui, sans-serif; }
  main { max-width: 480px; margin: 0 auto; }
  h1 { font-size: 1.35rem; margin: 0 0 6px; }
  p { color: #aab; margin: 0 0 18px; }
  .step { background: #1e1e2f; border: 1px solid #2c2f45; border-radius: 14px; padding: 16px; margin-bottom: 14px; }
  .n { color: #64b5f6; font-weight: 700; margin-right: 6px; }
  a.btn { display: block; text-align: center; padding: 14px; margin-top: 12px; border-radius: 12px;
          background: #1976d2; color: #fff; text-decoration: none; font-weight: 600; }
  a.btn.second { background: #2e7d32; }
  .small { font-size: .9rem; color: #889; margin-top: 10px; }
  .warn { color: #f59e0b; }
</style></head><body><main>
<h1>Apple Watch to hms-cpap</h1>
<p>Sends your watch's sleep stages, blood oxygen, heart rate and breathing rate to this hms-cpap, and nowhere else.</p>
)";
    if (!plain) {
        page += R"(<p class="warn">Set it up first: on hms-cpap's Devices page, press "Set up" on the Apple Watch card, then scan the code again.</p>
</main></body></html>
)";
        return page;
    }
    page += R"(<div class="step"><span class="n">1</span>Add the Shortcut to this iPhone.
<a class="btn" href="shortcut">Add the Shortcut</a>
<div class="small">Keep its name as it is: step 2 finds it by name.</div></div>
<div class="step"><span class="n">2</span>Connect it to this hms-cpap. It runs once and keeps the address and the key on this iPhone.
<a class="btn second" id="connect" href="#">Connect it to this hms-cpap</a>
<div class="small">The first time, iOS asks to let the Shortcut read Health and reach this address. Allow both.</div></div>
<div class="step"><span class="n">3</span>Send your nights: run "Send my night to hms-cpap" from the Shortcuts app.
<div class="small">To send them every morning: Shortcuts, Automation, New, Alarm is stopped (or a time of day), Run Immediately, then choose this Shortcut.</div></div>
<script>
  // This install's address as this phone reached it: this page's own, less "/phone".
  var address = location.href.replace(/[?#].*$/, '').replace(/\/phone$/, '');
  var token = ")" + token + R"(";
  var name = ")" + std::string(kShortcutName) + R"(";
  document.getElementById('connect').href =
    'shortcuts://run-shortcut?name=' + encodeURIComponent(name) +
    '&input=text&text=' + encodeURIComponent(address + '\n' + token);
</script>
</main></body></html>
)";
    return page;
}

namespace {

Answer refuse(int status, const std::string& words) {
    Answer a;
    a.status = status;
    a.body["ok"]    = false;
    a.body["error"] = words;
    return a;
}

Json::Value kindJson(const KindCount& read, const watch_store::Filed& filed) {
    Json::Value v(Json::objectValue);
    v["new"]     = filed.added;
    v["held"]    = filed.held;
    v["skipped"] = read.skipped;
    return v;
}

}  // namespace

Answer takeUpload(IDatabase& db, const std::string& token, const std::string& authorization,
                  const std::string& body, const watch_night::WallOffset& wall_offset) {
    if (token.empty()) return refuse(404, "Not found");
    if (!bearerMatches(authorization, token))
        return refuse(401, "The token is missing or is not this install's");

    std::string why;
    const auto batch = readHealthAutoExport(body, &why);
    if (!batch) return refuse(400, why);
    // SDD-098 (Albin): an upload whose sleep comes as nightly
    // totals ("Summarize Data" on) is refused whole, readings included. Its
    // readings are stamped at other instants than the same readings sent
    // unsummarized, so storing them would keep a night twice.
    if (batch->summarized_sleep > 0) {
        Answer a = refuse(422, "The sleep in this upload is nightly totals, with no stages. Turn \"Summarize "
                               "Data\" off in the automation and send it again. Nothing was stored.");
        a.body["summarized_sleep"] = batch->summarized_sleep;
        return a;
    }

    // Each kind is filed on its own, so the answer can say what each brought.
    std::vector<Reading> spo2, hr, resp;
    for (const auto& r : batch->readings) {
        if (r.kind == kKindSpo2) spo2.push_back(r);
        else if (r.kind == kKindHeartRate) hr.push_back(r);
        else resp.push_back(r);
    }
    const auto stages_filed = watch_store::fileStages(db, batch->stages, wall_offset);
    const auto spo2_filed   = watch_store::fileReadings(db, spo2);
    const auto hr_filed     = watch_store::fileReadings(db, hr);
    const auto resp_filed   = watch_store::fileReadings(db, resp);
    if (!stages_filed.ok || !spo2_filed.ok || !hr_filed.ok || !resp_filed.ok)
        return refuse(500, "The database did not take the upload");

    Answer a;
    a.body["ok"] = true;
    if (!batch->client.empty()) a.body["client"] = batch->client;
    Json::Value& sleep = a.body["sleep"] = kindJson(batch->sleep, stages_filed);
    sleep["no_stage"] = batch->no_stage;
    a.body["spo2"]       = kindJson(batch->spo2, spo2_filed);
    a.body["heart_rate"] = kindJson(batch->heart_rate, hr_filed);
    a.body["resp_rate"]  = kindJson(batch->resp_rate, resp_filed);
    a.body["no_offset"]     = batch->no_offset;
    a.body["other_metrics"] = batch->other_metrics;
    if (!batch->other_metric_names.empty()) {
        Json::Value names(Json::arrayValue);
        for (const auto& n : batch->other_metric_names) names.append(n);
        a.body["other_metric_names"] = names;   // which kinds were sent and not read
    }

    // The upload is the event: the nights it touched are built again now,
    // when it stored anything new.
    const int added = stages_filed.added + spo2_filed.added + hr_filed.added + resp_filed.added;
    Json::Value days(Json::arrayValue);
    Json::Value nights(Json::arrayValue);
    if (added > 0) {
        const auto touched = watch_store::sleepDaysOf(*batch, wall_offset);
        for (const auto& d : touched) days.append(d);
        for (const auto& f : watch_store::rebuild(db, touched, wall_offset)) nights.append(f);
    }
    a.body["sleep_days"] = days;
    a.body["nights"]     = static_cast<int>(nights.size());
    return a;
}

}  // namespace hms_cpap::apple_health
