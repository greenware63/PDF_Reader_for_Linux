#include "ui/SignatureDisplaySanitizer.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

#define REQUIRE(cond)                                                                         \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #cond << "\n";                                  \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

#define REQUIRE_EQ(a, b)                                                                      \
    do {                                                                                      \
        if (!((a) == (b))) {                                                                  \
            std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << " ("        \
                      << __func__ << "): " << #a << " != " << #b << "\n";                     \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

size_t countUtf8CodePoints(std::string_view s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

void testCleanStrings() {
    std::cout << "[1] Testing clean single-script strings...\n";
    const std::vector<std::string> clean = {
        "Alice Example",
        "Jos\xC3\xA9 \xC3\x81lvarez",                 // Latin with diacritics
        "\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD",           // Pure Cyrillic ("Иван")
        "\xCE\x93\xCE\xB5\xCF\x8E\xCF\x81\xCE\xB3\xCE\xB9\xCE\xBF\xCF\x82",  // Pure Greek
        "\xD8\xB3\xD8\xAC\xD8\xA7\xD8\xAF",           // Pure Persian
        "\xE5\xB1\xB1\xE7\x94\xB0\xE5\xA4\xAA\xE9\x83\x8E",  // Pure CJK
        "<b>Not HTML</b> &amp; <script>alert(1)</script>",   // Markup must never be interpreted
    };
    for (const auto& s : clean) {
        const auto r = ui::sanitizeDisplayString(s);
        REQUIRE_EQ(r.text, s);
        REQUIRE(!r.wasModified);
        REQUIRE(!r.hadControls);
        REQUIRE(!r.hadBidi);
        REQUIRE(!r.hadInvisible);
        REQUIRE(!r.mixedScripts);
        REQUIRE(!r.truncated);
        REQUIRE(!r.hadInvalidUtf8);
    }
}

void testInvalidUtf8() {
    std::cout << "[2] Testing strict UTF-8 decoding (invalid bytes -> U+FFFD)...\n";
    const std::string kRepl = "\xEF\xBF\xBD";

    // Lone continuation byte, invalid 0xFF, overlong 2-byte, overlong 3-byte, UTF-16 surrogate, >U+10FFFF, truncated.
    const std::vector<std::string> badInputs = {
        std::string("A\x80" "B", 3),
        std::string("A\xFF" "B", 3),
        std::string("A\xC0\xAF" "B", 4),
        std::string("A\xE0\x80\xAF" "B", 5),
        std::string("A\xED\xA0\x80" "B", 5),
        std::string("A\xF4\x90\x80\x80" "B", 6),
        std::string("A\xE2\x82", 3),
        std::string("A\xF0\x9F\x98", 4),
    };
    for (const auto& raw : badInputs) {
        const auto r = ui::sanitizeDisplayString(raw);
        REQUIRE(r.hadInvalidUtf8);
        REQUIRE(r.wasModified);
        REQUIRE(r.text.find(kRepl) != std::string::npos);
    }
}

void testControlsAndNewlines() {
    std::cout << "[3] Testing C0/C1 controls and newline collapse...\n";

    // Newlines (\n, \r\n, \r, \v, \f), tab, C1 NEL (U+0085), U+2028, U+2029 collapse to single ASCII spaces.
    {
        const auto r = ui::sanitizeDisplayString("Alice\nBob\r\nCorp\rDept\tUnit\vSec\fEnd\xC2\x85Next\xE2\x80\xA8Line\xE2\x80\xA9Para");
        REQUIRE_EQ(r.text, std::string("Alice Bob Corp Dept Unit Sec End Next Line Para"));
        REQUIRE(r.hadControls);
        REQUIRE(r.wasModified);
        REQUIRE(r.text.find('\n') == std::string::npos);
        REQUIRE(r.text.find('\r') == std::string::npos);
        REQUIRE(r.text.find('\t') == std::string::npos);
    }

    // Embedded NUL, BEL, ESC, DEL, C1 CSI (U+009B) removed completely.
    {
        std::string raw("Ok");
        raw.push_back('\0');
        raw.append("\x07\x1B[31mRed\x7F\xC2\x9B" "Done");
        const auto r = ui::sanitizeDisplayString(raw);
        REQUIRE_EQ(r.text, std::string("Ok[31mRedDone"));
        REQUIRE(r.hadControls);
        REQUIRE(r.wasModified);
    }
}

void testBidiControls() {
    std::cout << "[4] Testing bidirectional control stripping...\n";

    // Every single required bidi control: U+202A..U+202E, U+2066..U+2069, U+200E, U+200F, U+061C.
    const std::vector<std::string> bidiTokens = {
        "\xE2\x80\xAA",  // U+202A LRE
        "\xE2\x80\xAB",  // U+202B RLE
        "\xE2\x80\xAC",  // U+202C PDF
        "\xE2\x80\xAD",  // U+202D LRO
        "\xE2\x80\xAE",  // U+202E RLO
        "\xE2\x81\xA6",  // U+2066 LRI
        "\xE2\x81\xA7",  // U+2067 RLI
        "\xE2\x81\xA8",  // U+2068 FSI
        "\xE2\x81\xA9",  // U+2069 PDI
        "\xE2\x80\x8E",  // U+200E LRM
        "\xE2\x80\x8F",  // U+200F RLM
        "\xD8\x9C",      // U+061C ALM
    };

    for (const auto& tok : bidiTokens) {
        const std::string raw = "Trusted" + tok + "Signer";
        const auto r = ui::sanitizeDisplayString(raw);
        REQUIRE_EQ(r.text, std::string("TrustedSigner"));
        REQUIRE(r.hadBidi);
        REQUIRE(r.wasModified);
    }
}

void testInvisibleAndZeroWidth() {
    std::cout << "[5] Testing invisible, zero-width, tag, and variation-selector stripping...\n";

    const std::vector<std::string> invTokens = {
        "\xE2\x80\x8B",      // U+200B ZWSP
        "\xE2\x80\x8C",      // U+200C ZWNJ
        "\xE2\x80\x8D",      // U+200D ZWJ
        "\xE2\x81\xA0",      // U+2060 Word Joiner
        "\xEF\xBB\xBF",      // U+FEFF BOM / ZWNBSP
        "\xC2\xAD",          // U+00AD Soft Hyphen
        "\xEF\xB8\x8F",      // U+FE0F Variation Selector-16
        "\xF3\xA0\x80\x81",  // U+E0001 Language Tag
        "\xF3\xA0\x81\x81",  // U+E0041 Tag Latin Capital Letter A
        "\xF3\xA0\x84\x80",  // U+E0100 Variation Selector Supplement
    };

    for (const auto& tok : invTokens) {
        const std::string raw = "Real" + tok + "Name";
        const auto r = ui::sanitizeDisplayString(raw);
        REQUIRE_EQ(r.text, std::string("RealName"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }
}

void testWhitespaceAndLengthCap() {
    std::cout << "[6] Testing whitespace collapse and code-point length cap...\n";

    {
        const auto r = ui::sanitizeDisplayString("   Alice   \xC2\xA0  \xE3\x80\x80 Bob   ");
        REQUIRE_EQ(r.text, std::string("Alice Bob"));
        REQUIRE(r.wasModified);
        REQUIRE(!r.truncated);
    }

    {
        const std::string longAscii(300, 'X');
        const auto r = ui::sanitizeDisplayString(longAscii, 32);
        REQUIRE(r.truncated);
        REQUIRE(r.wasModified);
        REQUIRE_EQ(countUtf8CodePoints(r.text), 32U);
        REQUIRE(r.text.ends_with("\xE2\x80\xA6"));  // U+2026 ellipsis
    }

    {
        // Multi-byte UTF-8 truncation must never split a code point.
        std::string longUtf8;
        for (int i = 0; i < 40; ++i) {
            longUtf8.append("\xC3\xA9");  // 'é'
        }
        const auto r = ui::sanitizeDisplayString(longUtf8, 10);
        REQUIRE(r.truncated);
        REQUIRE_EQ(countUtf8CodePoints(r.text), 10U);
        REQUIRE(!ui::sanitizeDisplayString(r.text, 10).hadInvalidUtf8);
    }

    {
        const auto r0 = ui::sanitizeDisplayString("Hello", 0);
        REQUIRE(r0.truncated);
        REQUIRE(r0.text.empty());
        const auto r1 = ui::sanitizeDisplayString("Hello", 1);
        REQUIRE(r1.truncated);
        REQUIRE_EQ(r1.text, std::string("\xE2\x80\xA6"));
    }
}

void testMixedScripts() {
    std::cout << "[7] Testing mixed Latin + Cyrillic/Greek lookalike detection...\n";

    // Latin 'P' + Cyrillic 'а' (U+0430) + "ypal"
    {
        const auto r = ui::sanitizeDisplayString("P\xD0\xB0ypal");
        REQUIRE(r.mixedScripts);
        REQUIRE_EQ(r.text, std::string("P\xD0\xB0ypal"));
    }

    // Latin 'A' + Greek 'α' (U+03B1) + "lpha"
    {
        const auto r = ui::sanitizeDisplayString("A\xCE\xB1lpha");
        REQUIRE(r.mixedScripts);
    }

    // Pure Latin with numbers/punctuation must NOT flag mixedScripts.
    {
        const auto r = ui::sanitizeDisplayString("Acme Corp., LLC (2026)");
        REQUIRE(!r.mixedScripts);
    }

    // Pure Cyrillic with numbers must NOT flag mixedScripts.
    {
        const auto r = ui::sanitizeDisplayString("\xD0\x98\xD0\xB2\xD0\xB0\xD0\xBD 2026");
        REQUIRE(!r.mixedScripts);
    }
}

void testRfc2253CommonNameExtraction() {
    std::cout << "[8] Testing RFC 2253 / OpenSSL oneline CN extractor with hostile subjects...\n";

    // Escaped comma in CN (standard RFC 2253).
    {
        const auto r = ui::extractCommonNameFromSubject("CN=Acme\\, Inc.,O=Example Corp,C=US");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("Acme, Inc."));
    }

    // OpenSSL XN_FLAG_ONELINE spacing with escaped comma.
    {
        const auto r = ui::extractCommonNameFromSubject("C = US, O = Example, CN = Alice\\, PhD");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("Alice, PhD"));
    }

    // Multi-valued RDN ('+') and escaped plus ('\+').
    {
        const auto r = ui::extractCommonNameFromSubject("O=Example+CN=Bob\\+Alice\\, Jr.,C=US");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("Bob+Alice, Jr."));
    }

    // Hostile subject: embedded newline, bidi RLO, markup <b>, escaped comma.
    {
        const auto r = ui::extractCommonNameFromSubject(
            "CN=<b>Evil\\, LLC</b>\nAdmin\xE2\x80\xAE,O=BadOrg");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("<b>Evil, LLC</b> Admin"));
        REQUIRE(r.sanitized.hadControls);
        REQUIRE(r.sanitized.hadBidi);
        REQUIRE(r.sanitized.wasModified);
    }

    // RFC 2253 hex escapes (\C3\A9 -> é, \0A -> newline collapsed).
    {
        const auto r = ui::extractCommonNameFromSubject("CN=Caf\\C3\\A9\\0ABar,O=Org");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("Caf\xC3\xA9 Bar"));
        REQUIRE(r.sanitized.hadControls);
    }

    // OID 2.5.4.3 alias for CN.
    {
        const auto r = ui::extractCommonNameFromSubject("2.5.4.3=OID Signer,C=US");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("OID Signer"));
    }

    // Quoted legacy value containing comma and plus.
    {
        const auto r = ui::extractCommonNameFromSubject("CN=\"Quoted, Name + Co.\",O=Org");
        REQUIRE(r.extractedCn);
        REQUIRE_EQ(r.displayName, std::string("Quoted, Name + Co."));
    }

    // Fallback cases: no CN, multiple CNs, malformed trailing backslash, non-DN string, BER #hex.
    {
        const auto noCn = ui::extractCommonNameFromSubject("O=Org Only,C=US");
        REQUIRE(!noCn.extractedCn);
        REQUIRE_EQ(noCn.displayName, std::string("O=Org Only,C=US"));

        const auto multiCn = ui::extractCommonNameFromSubject("CN=First,O=Org,CN=Second");
        REQUIRE(!multiCn.extractedCn);
        REQUIRE_EQ(multiCn.displayName, std::string("CN=First,O=Org,CN=Second"));

        const auto badEsc = ui::extractCommonNameFromSubject("CN=Dangling\\");
        REQUIRE(!badEsc.extractedCn);
        REQUIRE_EQ(badEsc.displayName, std::string("CN=Dangling\\"));

        const auto plain = ui::extractCommonNameFromSubject("Just a raw name\xE2\x80\xAE");
        REQUIRE(!plain.extractedCn);
        REQUIRE_EQ(plain.displayName, std::string("Just a raw name"));
        REQUIRE(plain.sanitized.hadBidi);

        const auto berHex = ui::extractCommonNameFromSubject("CN=#04024869,O=Org");
        REQUIRE(!berHex.extractedCn);
        REQUIRE_EQ(berHex.displayName, std::string("CN=#04024869,O=Org"));
    }
}

}  // namespace

int main() {
    testCleanStrings();
    testInvalidUtf8();
    testControlsAndNewlines();
    testBidiControls();
    testInvisibleAndZeroWidth();
    testWhitespaceAndLengthCap();
    testMixedScripts();
    testRfc2253CommonNameExtraction();

    std::cout << "ALL SIGNATURE DISPLAY SANITIZER TESTS PASSED!\n";
    return 0;
}
