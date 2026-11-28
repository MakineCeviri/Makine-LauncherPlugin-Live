// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Makine Çeviri. Commons Clause applies — see LICENSE.

// Everything around the reading loop that MakineLive.exe had besides the overlay: where the
// translation goes (the launcher overlay, Makine TV, a phone / tablet page, an OBS browser
// source), Discord, installing Makine TV, the server's announcements, the support log and the
// donation link. Kept out of engine.cpp so the reading pipeline stays separate.

#include "engine.h"

#include "gzip_store.h"
#include "jsonutil.h"
#include "unitext.h"
#include "webos_install.h"
#include "winutil.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <string>
#include <thread>

using json = nlohmann::json;
using makine::plugin::Result;

namespace live {

namespace {

constexpr const char* kDonateUrl = "https://makineceviri.org/destek";   // the site redirects to the donation page
constexpr size_t kLogRingBytes = 512 * 1024;
// The end of the log file in the support log. The upload is stored gzip (no compression) and the server takes up to
// 3 MB: room is left for the header.
constexpr size_t kSupportLogBytes = 2816 * 1024;

std::string dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string str(const json& j, const char* key)
{
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string();
}

bool flag(const json& j, const char* key)
{
    return j.is_object() && j.contains(key)
           && ((j[key].is_boolean() && j[key].get<bool>()) || (j[key].is_number() && j[key].get<double>() != 0));
}

double num(const json& j, const char* key, double def)
{
    return j.is_object() && j.contains(key) && j[key].is_number() ? j[key].get<double>() : def;
}

std::string nowText()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

const json& installGuide()
{
    static const json g = {
        {"android", json::array({"TV'de Ayarlar › Cihaz Tercihleri › Hakkında › Derleme'ye 7 kez basın (Geliştirici seçenekleri açılır).",
                                 "Ayarlar › Cihaz Tercihleri › Geliştirici seçenekleri › Ağ üzerinden hata ayıklama (ADB) seçeneğini açın.",
                                 "TV'nin adresini aşağıdan seçin (ya da yazın) ve Kur'a basın; TV'de çıkan soruya İzin ver deyin."})},
        {"firetv", json::array({"Fire TV'de Ayarlar › My Fire TV › Hakkında › cihaz adına 7 kez basın.",
                                "Ayarlar › My Fire TV › Geliştirici Seçenekleri › ADB hata ayıklama: Açık.",
                                "TV'nin adresini seçin ve Kur'a basın; TV'deki soruya İzin ver deyin."})},
        {"lg", json::array({"TV'de LG Content Store'dan Developer Mode uygulamasını kurun ve LG geliştirici hesabınızla girin.",
                            "Developer Mode'da Dev Mode Status'u açın (TV yeniden başlar); uygulamayı yeniden açıp Key Server'ı da açın.",
                            "TV'nin adresini seçin (Tara) ya da yazın, Developer Mode ekranındaki 6 karakterlik Passphrase'i girin ve Kur'a basın."})},
    };
    return g;
}

} // namespace

// ── log ring: the plugin's own log lines, for the support log ───────────────

void Engine::logLine(int32_t level, const std::string& message)
{
    m_host.log(level, message);
    static const char* names[] = {"debug", "info", "warn", "error"};
    std::string line = nowText() + " " + names[std::clamp(level, 0, 3)] + " " + message + "\n";
    std::lock_guard lock(m_logMutex);
    m_logFile.write(line);
    m_logBytes += line.size();
    m_logRing.push_back(std::move(line));
    while (m_logBytes > kLogRingBytes && !m_logRing.empty()) {
        m_logBytes -= m_logRing.front().size();
        m_logRing.pop_front();
    }
}

void Engine::logStreak(const std::string& stream, const std::string& key, int32_t level, const std::string& message)
{
    bool first = false;
    {
        std::lock_guard lock(m_mutex);
        std::string& cur = m_streaks[stream];
        if (key.empty() && cur.empty()) return;
        first = key != cur;
        cur = key;
    }
    logLine(first ? level : MAKINE_LOG_DEBUG, message);
}

void Engine::logSummary(bool reading)
{
    const auto p50 = [](const std::deque<double>& xs) -> std::string {
        if (xs.empty()) return "—";
        std::vector<double> v(xs.begin(), xs.end());
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        return std::to_string(static_cast<int64_t>(std::nearbyint(v[v.size() / 2]))) + " ms";
    };
    Summary s;
    std::string tail;
    {
        std::lock_guard lock(m_mutex);
        s = {now(), m_lines, m_dispatched, m_linesTotal, m_dropSuperseded, m_dropStale, m_dropWaited, m_failedParts, m_errors, m_byOrigin};
        tail = " | OCR p50 " + p50(m_ocrMs) + " · havuz p50 " + p50(m_poolMs) + " · çeviri p50 " + p50(m_apiMs)
               + " | iş kuyruğu " + std::to_string(m_jobs.size()) + " · yolda " + std::to_string(m_inflight.size())
               + " · önbellek " + std::to_string(m_cache.size()) + " · satır defteri " + std::to_string(m_lineBook.size());
        if (!reading) tail += " | okuma durdu, bu oturumda " + std::to_string(m_sessionLines) + " satır çevrildi";
    }
    const Summary was = std::exchange(m_summary, s);
    if (was.at < 0) return;   // the first call only sets the baseline
    const auto d = [](int a, int b) { return std::to_string(a - b); };
    if (reading && s.lines == was.lines && s.dispatched == was.dispatched && s.translated == was.translated
        && s.failed == was.failed && s.errors == was.errors)
        return;   // a quiet minute (menus, no subtitle): nothing to say
    std::string origins;
    for (const auto& [origin, n] : s.byOrigin) {
        const auto it = was.byOrigin.find(origin);
        const int delta = n - (it == was.byOrigin.end() ? 0 : it->second);
        if (delta) origins += (origins.empty() ? "" : ", ") + origin + " " + std::to_string(delta);
    }
    logLine(MAKINE_LOG_INFO, "Özet " + std::to_string(static_cast<int>(std::nearbyint(s.at - was.at))) + " sn: yeni satır +"
                                 + d(s.lines, was.lines) + " · gönderilen +" + d(s.dispatched, was.dispatched) + " · çevrilen +"
                                 + d(s.translated, was.translated) + (origins.empty() ? "" : " (" + origins + ")") + " · cevapsız +"
                                 + d(s.failed, was.failed) + " · yeni okumayla geçen +" + d(s.superseded, was.superseded)
                                 + " · bayat +" + d(s.stale, was.stale) + " · beklerken düşen +" + d(s.waited, was.waited)
                                 + " · hata +" + d(s.errors, was.errors) + tail);
}

std::string Engine::supportSnapshotLocked() const
{
    const auto median = [](const std::deque<double>& xs) -> std::string {
        if (xs.empty()) return "—";
        std::vector<double> v(xs.begin(), xs.end());
        std::sort(v.begin(), v.end());
        return std::to_string(static_cast<int64_t>(std::nearbyint(v[v.size() / 2]))) + " ms";
    };
    const json& sys = systemInfo();
    const bool console = m_mode == "console";
    std::string origins;
    for (const auto& [origin, n] : m_byOrigin) origins += (origins.empty() ? "" : ", ") + origin + " " + std::to_string(n);
    const json reason = reasonLocked();
    const auto pool = m_poolLocal.find(m_poolSlug);
    std::string s;
    const auto row = [&s](const std::string& k, const std::string& v) { s += k + ": " + v + "\n"; };
    row("sürüm", m_init.version + " (Makine " + m_init.launcherVersion + ")");
    row("zaman", nowText());
    row("açık", std::to_string(static_cast<int64_t>(std::time(nullptr)) - m_startedAt) + " sn");
    row("sistem", sys.value("os", std::string("?")) + " · " + sys.value("cpu", std::string("?")) + " · RAM "
                      + (sys.contains("ram_gb") ? sys["ram_gb"].dump() : std::string("?")) + " GB · ekran "
                      + sys.value("screen", std::string("?")) + " ×" + (sys.contains("scale") ? sys["scale"].dump() : std::string("?"))
                      + " · " + (sys.contains("monitors") ? sys["monitors"].dump() : std::string("?")) + " monitör");
    row("hesap", m_loginState + (m_user.empty() ? "" : " · " + m_user + (m_role.empty() ? "" : " (" + m_role + ")")));
    row("oyun", console ? std::string(console::kGameName) + " (konsol)"
                        : (m_gameName.empty() ? std::string("—") : m_gameName + " · " + m_gameSlug)
                              + (m_gameUnknown ? " · tanınmadı" : ""));
    row("mod", m_mode + (console ? " · çıktı " + m_output + (m_obs ? " + OBS" : "") : std::string()));
    row("okuma", m_running ? "açık, " + std::to_string(static_cast<int64_t>(std::time(nullptr)) - m_readingSince) + " sn" : "kapalı");
    row("durum", m_status + (reason.is_object() ? " · engel " + reason.value("code", std::string()) : std::string())
                     + (m_notice.empty() ? std::string() : " · uyarı " + m_notice));
    row("bakım", m_maintenance ? "evet" : m_blocked ? "sürüm desteklenmiyor" : "hayır");
    row("satırlar", "okunan " + std::to_string(m_lines) + " · gönderilen " + std::to_string(m_dispatched) + " · çevrilen "
                        + std::to_string(m_linesTotal) + " (bu okumada " + std::to_string(m_sessionLines) + ")"
                        + (origins.empty() ? "" : " · " + origins));
    row("düşen", "cevapsız " + std::to_string(m_failedParts) + " · yeni okumayla geçen " + std::to_string(m_dropSuperseded)
                     + " · bayat " + std::to_string(m_dropStale) + " · beklerken " + std::to_string(m_dropWaited)
                     + " · sunucunun çöp saydığı " + std::to_string(m_skipKeys.size()));
    row("süreler", "OCR p50 " + median(m_ocrMs) + " · havuz p50 " + median(m_poolMs) + " · çeviri p50 " + median(m_apiMs));
    row("içerde", "iş kuyruğu " + std::to_string(m_jobs.size()) + " · yolda " + std::to_string(m_inflight.size()) + " · önbellek "
                      + std::to_string(m_cache.size()) + " · satır defteri " + std::to_string(m_lineBook.size()) + " · sonuç "
                      + std::to_string(m_results.size()));
    row("yerel havuz", m_poolSlug.empty() ? "—"
                                          : m_poolSlug + " · " + (pool == m_poolLocal.end() ? std::string("özet yok")
                                                                                             : std::to_string(pool->second.local) + " onaylı satır"));
    row("hatalar", std::to_string(m_errors) + (m_lastError.empty() ? "" : " · son: " + m_lastError));
    std::string streaks;
    for (const auto& [stream, key] : m_streaks)
        if (!key.empty()) streaks += (streaks.empty() ? "" : ", ") + stream + " " + key;
    if (!streaks.empty()) row("süren sorun", streaks);
    return s;
}

void Engine::onLogRequest(const std::string& requestId)
{
    {
        std::lock_guard lock(m_mutex);
        if (requestId.empty() || requestId == m_logSending) return;
        m_logSending = requestId;
    }
    post([this, requestId] {
        logLine(MAKINE_LOG_INFO, "Makine Live ekibi bu oturumun kaydını istedi; gönderiliyor");
        std::string head;
        {
            std::lock_guard lock(m_mutex);
            head = "──── Makine Live günlüğü\n" + supportSnapshotLocked() + "\n";
        }
        // The log file holds the sessions before this one too (a restart after the problem); the ring is what this
        // session logged when the file could not be opened
        std::string body;
        std::vector<std::string> ringLines;
        bool fromFile = false;
        {
            std::lock_guard lock(m_logMutex);
            fromFile = m_logFile.isOpen();
            if (fromFile) body = m_logFile.tail(kSupportLogBytes);
            for (const auto& l : m_logRing) {
                if (!fromFile) body += l;
                ringLines.push_back(l);
            }
        }
        const std::string text = head + "──── kayıt (" + (fromFile ? "dosya, önceki oturumlarla" : "bellek") + ")\n" + body;
        // Our own store first (the portal reads it there); Sentry Logs through the launcher only when the upload is
        // refused for good. Sentry first left the team with logs the portal could not read (no token on the Worker).
        std::string gz = gzipStored(text);
        ApiResult r = m_server.uploadLog(requestId, gz);
        bool sentry = false;
        if (!r.ok() && !r.network() && r.status != 401 && r.status != 404) {
            json lines = json::array();
            for (size_t a = 0, b; a < head.size(); a = b + 1) {   // the header, one line each
                b = head.find('\n', a);
                if (b == std::string::npos) b = head.size();
                lines.push_back(head.substr(a, b - a));
            }
            for (const auto& l : ringLines) {
                // "<time> <level> <message>\n" (logLine)
                const size_t s1 = l.find(' '), s2 = s1 == std::string::npos ? s1 : l.find(' ', s1 + 1);
                const std::string level = s2 == std::string::npos ? "info" : l.substr(s1 + 1, s2 - s1 - 1);
                lines.push_back({{"level", level}, {"body", l.substr(0, l.size() - (!l.empty() && l.back() == '\n'))}});
            }
            json attrs = {{"log_request", requestId}};
            {
                std::lock_guard lock(m_mutex);
                attrs["mode"] = m_mode == "console" ? "konsol" : "pc";
                sentry = m_logInSentry == requestId;   // a log Sentry already took is not sent again
            }
            if (!sentry) {
                const Result viaSentry = m_host.call("telemetry.logs", dump({{"lines", lines}, {"attributes", attrs}}));
                sentry = viaSentry.status == MAKINE_OK && json::parse(viaSentry.json, nullptr, false) == json(true);
                if (sentry) {
                    std::lock_guard lock(m_mutex);
                    m_logInSentry = requestId;
                }
            }
            if (sentry) r = m_server.logSent(requestId);
        }
        if (!r.ok())
            logLine(MAKINE_LOG_WARN, "İstenen kayıt gönderilemedi (HTTP " + std::to_string(r.status) + "): " + r.error
                                         + " · bir sonraki bildirimde yeniden denenecek");
        {
            std::lock_guard lock(m_mutex);
            if (!r.ok()) {
                m_logSending.clear();   // the next report asks again
            } else {
                char hhmm[8];
                const std::time_t t = std::time(nullptr);
                std::tm tm{};
                localtime_s(&tm, &t);
                std::strftime(hhmm, sizeof hhmm, "%H:%M", &tm);
                // A card until the user closes it: the team asked for the log to look into a problem
                m_support = {{"time", hhmm}, {"sizeKb", std::max<size_t>(1, (sentry ? text.size() : gz.size()) / 1024)}};
            }
        }
        if (r.ok()) logLine(MAKINE_LOG_INFO, "Makine Live ekibinin istediği kayıt gönderildi");
        publish();
    });
}

// ── outputs ─────────────────────────────────────────────────────────────────

void Engine::startOutputs()
{
    // The modules change on their own threads; the screen hears it through a publish
    const auto changed = [weak = std::weak_ptr<Engine>(shared_from_this())] {
        if (const auto self = weak.lock()) self->post([self] { self->publish(); });
    };
    m_discord = std::make_shared<DiscordPresence>();
    m_discord->onChange(changed);
    m_discord->start();   // always on in the launcher: no setting (product decision)
    const auto logo = win::readFile(m_init.pluginDir + L"\\resources\\logo.webp");
    m_web = std::make_shared<SubtitleWeb>(logo ? *logo : std::string());
    m_web->onChange(changed);
    wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    m_tv = std::make_shared<TvLink>(GetComputerNameW(pc, &n) ? win::wideToUtf8(pc) : std::string("PC"));
    m_tv->onChange(changed);
    m_tv->start();
    applyOutputs();
    applyStyleOutputs();
}

void Engine::stopOutputs()
{
    if (m_discord) m_discord->stop();
    if (m_web) m_web->stop();
    if (m_tv) m_tv->close();
}

// Where a translation goes: the launcher overlay unless a console is shown on the TV / phone;
// Makine TV in console mode with output "tv"; the phone page (console, output "phone") and the
// OBS source share one local web server.
void Engine::applyOutputs()
{
    bool console = false, phone = false, obs = false, tv = false;
    std::optional<TvInfo> saved;
    std::string code;
    {
        std::lock_guard lock(m_mutex);
        console = m_mode == "console";
        phone = console && m_output == "phone";
        tv = console && m_output == "tv";
        obs = m_obs;
        saved = TvInfo::fromJson(m_tvSaved);
        code = m_tvCode;
    }
    if (m_web && phone && !m_web->lan()) {
        {
            std::lock_guard lock(m_mutex);
            m_firewallHeadsUp = !m_lanOnce;   // the first home-network listener: Windows will ask now
            m_lanOnce = true;
            saveSettings();
        }
        publish();
    }
    if (m_web) m_web->configure(phone || obs, phone);
    if (m_tv) m_tv->pair(tv ? saved : std::nullopt, code);
    publish();
}

void Engine::applyStyleOutputs()
{
    json s;
    {
        std::lock_guard lock(m_mutex);
        s = styleLocked();
    }
    const int size = static_cast<int>(num(s, "sizePx", 26));
    const int opacity = str(s, "preset") == "minimal" ? 0 : static_cast<int>(std::lround(num(s, "bandOpacity", 0.78) * 100));
    const std::string pos = str(s, "position") == "top" ? "ust" : "alt";
    json web = {{"size", size}, {"opacity", opacity}, {"pos", pos}};
    if (!str(s, "textColor").empty()) web["text"] = str(s, "textColor");
    if (!str(s, "bandColor").empty()) web["band"] = str(s, "bandColor");
    if (!str(s, "font").empty()) web["font"] = str(s, "font");
    if (s.contains("outlinePx") && s["outlinePx"].is_number()) web["outline"] = s["outlinePx"];
    if (s.contains("widthPct") && s["widthPct"].is_number()) web["width"] = s["widthPct"];
    if (s.contains("shadow") && s["shadow"].is_boolean()) web["shadow"] = s["shadow"];
    if (m_web) m_web->setStyle(web);
    const int tvOpacity = s.contains("bandOpacity") || str(s, "preset") == "minimal" ? opacity : 86;
    if (m_tv)
        m_tv->setStyle({{"t", "style"}, {"size", size}, {"pos", pos}, {"opacity", tvOpacity},
                        // optional fields (TV-app change): size relative to the screen height, safe area, lines, colours
                        {"relSize", 0.046}, {"safeArea", 0.05}, {"maxLines", 2},
                        {"text", str(s, "textColor").empty() ? "#ffffff" : str(s, "textColor")},
                        {"band", str(s, "bandColor").empty() ? "#0f1012" : str(s, "bandColor")}});
}

bool Engine::boxWanted() const
{
    std::lock_guard lock(m_mutex);
    return m_mode != "console" || m_output == "pc";
}

void Engine::routeLine(const Display& d, int chunk, int chunks)
{
    bool tv = false;
    {
        std::lock_guard lock(m_mutex);
        tv = m_mode == "console" && m_output == "tv";
    }
    ++m_lineSeq;
    const std::string text = text::toUtf8(d.text);
    if (tv && m_tv) m_tv->sendLine(m_lineSeq, text, d.kind, chunk, chunks);
    if (m_web && m_web->running()) m_web->sendLine(m_lineSeq, text, d.kind, chunk, chunks);
}

void Engine::routeClear()
{
    if (m_tv) m_tv->clear();
    if (m_web) m_web->clear();
}

void Engine::updateDiscord()
{
    if (!m_discord) return;
    std::optional<json> activity;
    {
        std::lock_guard lock(m_mutex);
        const bool console = m_mode == "console";
        if (m_running)
            activity = discordActivity(console ? std::string(console::kGameName) : m_gameName, m_readingSince, m_sessionLines,
                                       console, "", console ? std::string(console::kGameSlug) : m_gameSlug);
    }
    m_discord->set(std::move(activity));
}

// ── reason codes (OCR_KARAR §6): one sentence and one fix per code ──────────

namespace {

struct ReasonText {
    const char *code, *text, *action;
};

const ReasonText kReasons[] = {
    {"maintenance", "Makine Live şu an bakımda; bakım bitince kendiliğinden devam eder.", ""},
    {"update_required", "Makine Live'ın bu sürümü artık desteklenmiyor. Makine'yi güncelle.", "launcher.update"},
    {"signed_out", "Makine hesabınla giriş yap.", "login.start"},
    {"consent_required", "Okunan her satır Makine Çeviri'nin GTA VI çeviri havuzuna gider. Onaylarsan okuma başlar.", ""},   // the screen asks (consoleConsent)
    {"game_unidentified", "Oyun tanınamadı (adı ya da süreci bilinmiyor); bu oyun okunmuyor.", ""},
    {"offline", "Sunucuya ulaşılamıyor; bağlantı gelince devam eder.", "status.refresh"},
    {"source_missing", "Konsol görüntüsü görünmüyor. PS Remote Play, Xbox uygulaması ya da yakalama programını aç.", "console.sources"},
    {"source_minimized", "Konsol penceresi küçültülmüş. Pencereyi ekranda aç; başka pencerelerin altında kalabilir.", "console.sources"},
    {"source_small", "Konsol penceresi çok küçük. En az 960×540 yap.", ""},
    {"black_frame", "Görüntü siyah geliyor. Yakalama kartıyla PS5'te HDCP'yi kapat; Remote Play'i tam ekrandan çıkar.", ""},
    {"capture_failed", "Ekran okunamadı; yeniden deneniyor.", "status.refresh"},
    {"region_missing", "Okunacak altyazı bölgesini seç.", "region.pick"},
    {"game_missing", "Oyun algılanmadı. Oyunu Makine'den başlat.", ""},
    {"game_not_front", "Oyun önde değil; oyuna dönünce okuma sürer.", ""},
    {"tv_offline", "TV'ye ulaşılamıyor. Makine TV açık mı, bilgisayarla aynı ağda mı?", "tv.discover"},
    {"tv_bad_code", "TV kodu eşleşmedi. TV ekranındaki kodu yeniden gir.", "tv.pairForm"},
    {"quota", "Yeni çeviri sınırı doldu; havuzdaki çeviriler gelmeye devam ediyor.", ""},
    {"no_key", "Sunucu şu an yeni çeviri yapamıyor; havuzdaki çeviriler gelmeye devam ediyor.", ""},
    {"upstream", "Çeviri servisi yanıt vermedi; yeniden deneniyor.", ""},
    {"stopped", "Okuma durdu.", "start"},
};

// The server's announcement ids are integers; the screen may hand one back as a number or a string
int64_t announcementId(const json& v)
{
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number()) return static_cast<int64_t>(v.get<double>());
    if (!v.is_string()) return 0;
    const std::string s = v.get<std::string>();
    if (s.empty() || s.size() > 18 || s.find_first_not_of("0123456789") != std::string::npos) return 0;
    return std::stoll(s);
}

json reasonJson(const std::string& code)
{
    for (const ReasonText& r : kReasons)
        if (code == r.code) {
            // action: an invoke method the screen calls as is, or launcher.update / tv.pairForm (the screen's own);
            // none when the text is the whole answer
            json j = {{"code", r.code}, {"text", r.text}};
            if (*r.action) j["action"] = r.action;
            return j;
        }
    return nullptr;
}

} // namespace

// Only the most blocking reason at a time, in this order. stream_stalled / stream_poor / hdr_washed
// need the OCR pipeline's confidence and contrast figures: they come with the OCR rebuild.
json Engine::reasonLocked() const
{
    if (m_maintenance) {
        json r = reasonJson("maintenance");
        if (!m_serverMessage.empty()) r["text"] = m_serverMessage;
        return r;
    }
    if (m_blocked) return reasonJson("update_required");
    if (m_loginState == "signedOut") return reasonJson("signed_out");
    if (m_loginState == "offline") return reasonJson("offline");
    if (consentMissingLocked()) return reasonJson("consent_required");
    if (m_mode == "pc" && m_gameUnknown) return reasonJson("game_unidentified");   // shown before a start, too
    if (m_running && !m_captureCode.empty()) return reasonJson(m_captureCode);
    if (m_mode == "console" && m_output == "tv" && m_tv) {
        const std::string tv = m_tv->state().first;
        if (tv == "offline") return reasonJson("tv_offline");
        if (tv == "bad_code") return reasonJson("tv_bad_code");
    }
    if (!m_noticeCode.empty()) return reasonJson(m_noticeCode);
    return nullptr;
}

// Problems go where the player looks: with the subtitle on the TV, the TV shows them too.
void Engine::updateTvNote()
{
    std::string code, text;
    {
        std::lock_guard lock(m_mutex);
        if (m_mode != "console" || m_output != "tv" || !m_tv) return;
        const json r = reasonLocked();
        const std::string rc = r.is_object() ? r.value("code", std::string()) : std::string();
        if (m_running) {
            m_noteRunning = true;
            if (rc.rfind("source_", 0) == 0 || rc == "black_frame" || rc == "quota" || rc == "maintenance" || rc == "offline")
                code = rc;
        } else if (m_noteRunning) {
            code = "stopped";
        }
        if (code == m_noteCode) return;
        m_noteCode = code;
        if (!code.empty()) text = code == "maintenance" && r.is_object() ? r.value("text", std::string())
                                                                         : reasonJson(code).value("text", std::string());
    }
    m_tv->sendNote(code, text);
}

// ── state and methods for the launcher screen ───────────────────────────────

json Engine::outputsStateLocked() const
{
    const auto tvState = m_tv ? m_tv->state() : std::pair<std::string, std::string>{"idle", ""};
    json web = {{"running", false}};
    if (m_web) {
        const bool lan = m_mode == "console" && m_output == "phone";
        web = {{"running", m_web->running()},
               {"lan", m_web->lan()},
               {"port", m_web->port()},
               {"clients", m_web->clients()},
               {"obsUrl", m_web->obsUrl()},
               {"phoneUrl", lan ? m_web->phoneUrl() : std::string()},
               {"error", m_web->error()},
               {"firewallHeadsUp", m_firewallHeadsUp},
               {"firewallNote", lan ? "Telefon sayfası ev ağına açılır. Windows ilk seferde \"makine-plugin-host.exe\" için "
                                      "güvenlik duvarı izni sorar: Özel ağlar'ı seçip İzin ver'e basın. Makine Live kendisi "
                                      "kural eklemez; izin verilmezse telefon bağlanamaz."
                                    : ""}};
    }
    json tvInstall = m_tvInstall;
    tvInstall["apkAvailable"] = win::fileExists(m_init.pluginDir + L"\\resources\\makine-tv.apk");
    tvInstall["ipkAvailable"] = win::fileExists(m_init.pluginDir + L"\\resources\\makine-tv.ipk");
    tvInstall["guide"] = installGuide();
    return {
        {"output", m_output},
        {"obs", m_obs},
        {"web", web},
        {"tv", {{"state", tvState.first}, {"detail", tvState.second}, {"paired", m_tvSaved},
                {"found", m_tvFound}, {"searching", m_tvSearching},
                {"hopP50", m_tv ? m_tv->hop().p50 : 0.0}, {"hopP95", m_tv ? m_tv->hop().p95 : 0.0},
                {"firewallNote", "TV aramasında Windows \"makine-plugin-host.exe\" için güvenlik duvarı izni sorabilir: "
                                 "Özel ağlar'ı seçip İzin ver'e basın (TV'nin yanıtı bu izinle gelir). Makine Live kural eklemez."}}},
        {"tvInstall", tvInstall},
        {"discord", {{"connected", m_discord && m_discord->connected()}}},
        {"announcements", m_announcements},
        {"support", m_support},
        {"donate", {{"url", kDonateUrl}, {"seen", m_donateSeen}}},
    };
}

void Engine::onStatus(const json& data)
{
    if (!data.is_object() || !data.contains("announcements") || !data["announcements"].is_array()) return;
    std::lock_guard lock(m_mutex);
    for (const json& a : data["announcements"]) {
        const int64_t id = a.is_object() && a.contains("id") ? announcementId(a["id"]) : 0;
        if (id <= 0) continue;
        if (m_annSeen.count(id)) continue;
        m_annSeen.insert(id);
        m_announcements.push_back({{"id", id},
                                   {"kind", jstr(a, "kind", "info")},
                                   {"kindLabel", str(a, "kind_label").empty() ? "Duyuru" : str(a, "kind_label")},
                                   {"title", str(a, "title")},
                                   {"body", str(a, "body")},
                                   {"author", str(a, "author").empty() ? "Yönetici" : str(a, "author")},
                                   {"createdAt", str(a, "created_at")}});
    }
}

std::optional<Result> Engine::invokeOutputs(std::string_view method, const json& params)
{
    const auto ok = [](std::string_view m) { return Result::ok(dump({{"message", m}})); };
    if (method == "output.set") {
        const std::string out = str(params, "output");
        if (out != "pc" && out != "tv" && out != "phone")
            return Result::error(MAKINE_E_INVALID_ARGUMENT, "output: pc, tv ya da phone");
        {
            std::lock_guard lock(m_mutex);
            m_output = out;
            saveSettings();
        }
        routeClear();
        applyOutputs();
        return ok(out == "pc" ? "Altyazı bilgisayarda" : out == "tv" ? "Altyazı Makine TV'de" : "Altyazı telefonda / tablette");
    }
    if (method == "obs.set") {
        {
            std::lock_guard lock(m_mutex);
            m_obs = flag(params, "enabled");
            saveSettings();
        }
        applyOutputs();
        return Result::ok(dump({{"obsUrl", m_web ? m_web->obsUrl() : std::string()}}));
    }
    if (method == "tv.discover") {
        {
            std::lock_guard lock(m_mutex);
            if (m_tvSearching) return Result::error(MAKINE_E_BUSY, "TV zaten aranıyor.");
            m_tvSearching = true;
        }
        publish();
        post([this] {
            json found = json::array();
            try {
                for (const TvInfo& t : discoverTvs(1600)) found.push_back(t.toJson());
            } catch (...) {   // the searching flag must not stay on
            }
            {
                std::lock_guard lock(m_mutex);
                m_tvFound = found;
                m_tvSearching = false;
            }
            publish();
        });
        return ok("Ev ağında Makine TV aranıyor.");
    }
    if (method == "tv.pair") {
        // {id} from tv.discover, or {host, port?} ("connect by address"), and the code on the TV
        const std::string code = str(params, "code");
        if (code.empty()) return Result::error(MAKINE_E_INVALID_ARGUMENT, "TV ekranındaki kodu girin.");
        json chosen;
        {
            std::lock_guard lock(m_mutex);
            for (const json& t : m_tvFound)
                if (t.value("id", std::string()) == str(params, "id")) chosen = t;
        }
        if (chosen.is_null() && !str(params, "host").empty())
            chosen = {{"id", "adres:" + str(params, "host")}, {"name", str(params, "host")}, {"host", str(params, "host")},
                      {"port", static_cast<int>(num(params, "port", kTvPort))}};
        if (!TvInfo::fromJson(chosen)) return Result::error(MAKINE_E_NOT_FOUND, "Bu TV listede yok; yeniden arayın.");
        {
            std::lock_guard lock(m_mutex);
            m_tvSaved = chosen;
            m_tvCode = code;
            if (m_mode == "console") m_output = "tv";
            saveSettings();
        }
        applyOutputs();
        return ok("TV'ye bağlanılıyor.");
    }
    if (method == "tv.unpair") {
        {
            std::lock_guard lock(m_mutex);
            m_tvSaved = nullptr;
            m_tvCode.clear();
            saveSettings();
        }
        applyOutputs();
        return ok("TV bağlantısı kaldırıldı.");
    }
    if (method == "tv.install.scan") {
        const std::string platform = str(params, "platform");
        post([this, platform] {
            json hosts = json::array();
            for (const auto& h : adb::scanHosts(platform == "lg" ? 9922 : adb::kPort)) hosts.push_back(h);
            {
                std::lock_guard lock(m_mutex);
                m_tvInstall["hosts"] = hosts;
                m_tvInstall["hostsPlatform"] = platform == "lg" ? "lg" : "android";   // whose port they have open
                m_tvInstall["scanning"] = false;
            }
            publish();
        });
        {
            std::lock_guard lock(m_mutex);
            m_tvInstall["scanning"] = true;
        }
        publish();
        return ok("Ev ağında TV aranıyor.");
    }
    if (method == "tv.install") {
        // Android TV / Fire TV {platform, host, port?} over ADB; LG {platform: "lg", host, passphrase} over
        // the TV's developer mode (keyPort / sshPort only for tests against a fake TV)
        const std::string platform = str(params, "platform");
        const std::string host = str(params, "host");
        if (host.empty()) return Result::error(MAKINE_E_INVALID_ARGUMENT, "TV'nin adresini seçin.");
        const bool lg = platform == "lg";
        const std::string passphrase = str(params, "passphrase");
        if (lg && passphrase.find_first_not_of(" \t") == std::string::npos)
            return Result::error(MAKINE_E_INVALID_ARGUMENT, "Developer Mode ekranındaki 6 karakterlik Passphrase'i girin.");
        const int port = static_cast<int>(num(params, "port", adb::kPort));
        webos::Options lgOptions;
        lgOptions.keyPort = static_cast<int>(num(params, "keyPort", webos::kKeyPort));
        lgOptions.sshPort = static_cast<int>(num(params, "sshPort", webos::kSshPort));
        {
            std::lock_guard lock(m_mutex);
            if (m_tvInstall.value("state", std::string()) == "running") return Result::error(MAKINE_E_BUSY, "Kurulum sürüyor.");
            m_tvInstall["platform"] = platform.empty() ? "android" : platform;
            m_tvInstall["state"] = "running";
            m_tvInstall["step"] = "Hazırlanıyor…";
            m_tvInstall["message"] = "";
        }
        publish();
        // Minutes (a user prompt on the TV, LG's install stream): its own thread, not a net thread
        std::thread([self = shared_from_this(), host, port, lg, passphrase, lgOptions] {
          try {
            const auto setStep = [&](const std::string& s) {
                {
                    std::lock_guard lock(self->m_mutex);
                    self->m_tvInstall["step"] = s;
                }
                self->publish();
            };
            std::string error, note;
            if (lg) {
                const auto ipk = win::readFile(self->m_init.pluginDir + L"\\resources\\makine-tv.ipk");
                error = !ipk ? "Makine TV'nin LG paketi bu kurulumda yok (resources\\makine-tv.ipk)."
                             : webos::installIpk(host, passphrase, std::vector<uint8_t>(ipk->begin(), ipk->end()), setStep,
                                                 lgOptions);
            } else if (const auto apk = win::readFile(self->m_init.pluginDir + L"\\resources\\makine-tv.apk"); !apk) {
                error = "Makine TV paketi bu kurulumda yok (resources\\makine-tv.apk).";
            } else if (!self->m_adbKey.loadOrCreate(self->m_init.dataDir, error)) {
            } else {
                wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = {};
                DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
                const std::string name = "makine-live@" + (GetComputerNameW(pc, &n) ? win::wideToUtf8(pc) : std::string("PC"));
                error = adb::installApk(host, port, std::vector<uint8_t>(apk->begin(), apk->end()), self->m_adbKey, name,
                                        setStep, note);
            }
            {
                std::lock_guard lock(self->m_mutex);
                self->m_tvInstall["state"] = error.empty() ? "done" : "error";
                self->m_tvInstall["message"] = !error.empty() ? error : note.empty() ? "Makine TV kuruldu ve açıldı." : note;
            }
            self->logLine(error.empty() ? MAKINE_LOG_INFO : MAKINE_LOG_WARN,
                          "TV'ye kurulum (" + host + "): " + (error.empty() ? "tamam" : error));
            self->publish();
          } catch (...) {   // a thread that throws would end the plugin host
            {
                std::lock_guard lock(self->m_mutex);
                self->m_tvInstall["state"] = "error";
                self->m_tvInstall["message"] = "Kurulum beklenmedik bir hatayla yarıda kaldı.";
            }
            self->publish();
          }
        }).detach();
        return ok("Makine TV kuruluyor.");
    }
    if (method == "tv.install.saveFile") {
        // The package file into Downloads, for a USB stick or a manual install (LG)
        const std::string platform = str(params, "platform");
        const std::wstring name = platform == "lg" ? L"makine-tv.ipk" : L"makine-tv.apk";
        const auto data = win::readFile(m_init.pluginDir + L"\\resources\\" + name);
        if (!data) return Result::error(MAKINE_E_NOT_FOUND, "Bu paket bu kurulumda yok.");
        PWSTR dir = nullptr;
        if (SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &dir) != S_OK) {
            CoTaskMemFree(dir);
            return Result::error(MAKINE_E_FAILED, "İndirilenler klasörü bulunamadı.");
        }
        const std::wstring path = std::wstring(dir) + L"\\" + name;
        CoTaskMemFree(dir);
        if (!win::writeFileAtomic(path, *data)) return Result::error(MAKINE_E_FAILED, "Dosya kaydedilemedi.");
        return Result::ok(dump({{"message", "Kaydedildi: " + win::wideToUtf8(path)}, {"path", win::wideToUtf8(path)}}));
    }
    if (method == "announcement.read") {
        const int64_t id = params.is_object() && params.contains("id") ? announcementId(params["id"]) : 0;
        if (id <= 0) return Result::error(MAKINE_E_INVALID_ARGUMENT, "id gerekli.");
        {
            std::lock_guard lock(m_mutex);
            json kept = json::array();
            for (const json& a : m_announcements)
                if (a.value("id", int64_t(0)) != id) kept.push_back(a);
            m_announcements = kept;
        }
        post([this, id] { m_server.announcementRead(id); });
        publish();
        return ok("Okundu.");
    }
    if (method == "support.dismiss") {
        {
            std::lock_guard lock(m_mutex);
            m_support = nullptr;
        }
        publish();
        return ok("Kapatıldı.");
    }
    if (method == "donate" || method == "donate.dismiss") {
        {
            std::lock_guard lock(m_mutex);
            m_donateSeen = true;
            saveSettings();
        }
        if (method == "donate")
            post([this] {
                if (!m_host.call("ui.openUrl", dump({{"url", kDonateUrl}})).succeeded())
                    logLine(MAKINE_LOG_WARN, std::string("Bağış sayfası açılamadı: ") + kDonateUrl);
            });
        publish();
        return ok(method == "donate" ? "Bağış sayfası açılıyor." : "Kapatıldı.");
    }
    return std::nullopt;
}

} // namespace live
