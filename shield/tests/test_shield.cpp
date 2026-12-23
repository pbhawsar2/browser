#include "explorer/shield/content_shield.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[test_shield] FAIL at line " << __LINE__ << ": " #cond << "\n"; \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

int main() {
    using namespace explorer::shield;

    BraveAdblockShield shield({}, true);
    CHECK(shield.isEnabled());
    CHECK(shield.ruleCount() >= 45);

    // 1. Third-party ad script blocked by Brave adblock-rust.
    auto d1 = shield.evaluate("https://pagead2.googlesyndication.com/pagead/js/adsbygoogle.js",
                              "https://www.example.com/", ResourceKind::Script);
    CHECK(d1.block);

    // 2. YouTube ad endpoints blocked; YouTube main frame never blocked.
    auto d2 = shield.evaluate("https://www.youtube.com/pagead/viewthroughconversion",
                              "https://www.youtube.com/", ResourceKind::XhrOrFetch);
    CHECK(d2.block);
    auto d3 = shield.evaluate("https://www.youtube.com/watch?v=dQw4w9WgXcQ",
                              "https://www.youtube.com/", ResourceKind::MainFrame);
    CHECK(!d3.block);

    // 3. F8 fix: Segment/GTM blocked on normal sites, EXEMPTED on OTT/payment sites via @@ rules!
    auto d4 = shield.evaluate("https://cdn.segment.com/analytics.js/v1/abc/analytics.min.js",
                              "https://www.randomblog.com/", ResourceKind::Script);
    CHECK(d4.block);
    auto d5 = shield.evaluate("https://cdn.segment.com/analytics.js/v1/abc/analytics.min.js",
                              "https://www.jiohotstar.com/", ResourceKind::Script);
    CHECK(!d5.block);
    auto d6 = shield.evaluate("https://www.googletagmanager.com/gtm.js?id=GTM-123",
                              "https://www.zee5.com/", ResourceKind::Script);
    CHECK(!d6.block);

    // 4. ResourceKind::Ping matches $ping rule (facebook.com/tr$image,xmlhttprequest,ping)
    //    AND same URL with a non-matching ResourceKind (Script) MUST NOT collide in TL cache!
    auto dp = shield.evaluate("https://www.facebook.com/tr?id=123",
                              "https://www.example.com/", ResourceKind::Ping);
    CHECK(dp.block);
    auto dp_script = shield.evaluate("https://www.facebook.com/tr?id=123",
                                     "https://www.example.com/", ResourceKind::Script);
    CHECK(!dp_script.block);

    // 5. Instant On/Off toggle disables blocking immediately.
    shield.setEnabled(false);
    CHECK(!shield.isEnabled());
    auto d7 = shield.evaluate("https://pagead2.googlesyndication.com/pagead/js/adsbygoogle.js",
                              "https://www.example.com/", ResourceKind::Script);
    CHECK(!d7.block);

    shield.setEnabled(true);
    CHECK(shield.blockedCount() == 4);

    // 6. Binary .dat engine cache roundtrip + fingerprint invalidation on .txt update.
    {
        namespace fs = std::filesystem;
        fs::path tmp_dir = fs::temp_directory_path() / "explorer_test_shield_cache";
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);
        fs::create_directories(tmp_dir, ec);
        {
            std::ofstream f(tmp_dir / "custom.txt");
            f << "||custom-tracker-xyz.example^\n";
        }
        {
            BraveAdblockShield s1(tmp_dir, true);
            CHECK(fs::exists(tmp_dir / "engine.dat"));
            CHECK(fs::exists(tmp_dir / "engine.meta"));
            CHECK(s1.evaluate("https://custom-tracker-xyz.example/p.js",
                              "https://news.example/", ResourceKind::Script)
                      .block);
        }
        // Reload directly from binary engine.dat cache
        {
            BraveAdblockShield s2(tmp_dir, true);
            CHECK(s2.ruleCount() >= 46);
            CHECK(s2.evaluate("https://custom-tracker-xyz.example/p.js",
                              "https://news.example/", ResourceKind::Script)
                      .block);
        }
        // Modify .txt -> fingerprint changes -> cache rebuilds with new rule
        {
            std::ofstream f(tmp_dir / "custom.txt", std::ios::app);
            f << "||second-tracker-abc.example^\n";
        }
        {
            BraveAdblockShield s3(tmp_dir, true);
            CHECK(s3.evaluate("https://second-tracker-abc.example/a.js",
                              "https://news.example/", ResourceKind::Script)
                      .block);
        }
        fs::remove_all(tmp_dir, ec);
    }

    std::cout << "[test_shield] ALL PASSED (Brave adblock-rust rules=" << shield.ruleCount()
              << " blocked=" << shield.blockedCount() << ")\n";
    return 0;
}
