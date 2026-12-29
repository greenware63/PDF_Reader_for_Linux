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
    std::cout << "[5] Testing full Default_Ignorable_Code_Point + blank/replacement stripping...\n";

    // Classic invisible / zero-width / variation selectors / tags.
    const std::vector<std::string> baseInvTokens = {
        "\xE2\x80\x8B",      // U+200B ZWSP
        "\xE2\x80\x8C",      // U+200C ZWNJ
        "\xE2\x80\x8D",      // U+200D ZWJ
        "\xE2\x81\xA0",      // U+2060 Word Joiner
        "\xEF\xBB\xBF",      // U+FEFF BOM / ZWNBSP
        "\xC2\xAD",          // U+00AD Soft Hyphen
        "\xCD\x8F",          // U+034F Combining Grapheme Joiner
        "\xEF\xB8\x8F",      // U+FE0F Variation Selector-16
        "\xF3\xA0\x80\x80",  // U+E0000 unassigned Plane-14 default-ignorable
        "\xF3\xA0\x80\x81",  // U+E0001 Language Tag
        "\xF3\xA0\x81\x81",  // U+E0041 Tag Latin Capital Letter A
        "\xF3\xA0\x82\x80",  // U+E0080 unassigned tag-block default-ignorable
        "\xF3\xA0\x84\x80",  // U+E0100 Variation Selector Supplement
        "\xF3\xA0\x87\xB0",  // U+E01F0 unassigned Plane-14 default-ignorable
    };
    for (const auto& tok : baseInvTokens) {
        const auto r = ui::sanitizeDisplayString("Real" + tok + "Name");
        REQUIRE_EQ(r.text, std::string("RealName"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }

    // Hangul fillers: U+115F, U+1160, U+3164 ("blank name"), U+FFA0.
    const std::vector<std::string> hangulFillers = {
        "\xE1\x85\x9F",  // U+115F Hangul Choseong Filler
        "\xE1\x85\xA0",  // U+1160 Hangul Jungseong Filler
        "\xE3\x85\xA4",  // U+3164 Hangul Filler
        "\xEF\xBE\xA0",  // U+FFA0 Halfwidth Hangul Filler
    };
    for (const auto& tok : hangulFillers) {
        const auto r = ui::sanitizeDisplayString("Hangul" + tok + "Name");
        REQUIRE_EQ(r.text, std::string("HangulName"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }
    // Pure U+3164 blank name sanitizes to empty string.
    {
        const auto r = ui::sanitizeDisplayString("\xE3\x85\xA4\xE3\x85\xA4");
        REQUIRE(r.text.empty());
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }

    // Khmer inherent vowels (U+17B4..U+17B5) and Mongolian format/FVS (U+180B..U+180F).
    const std::vector<std::string> khmerMongolian = {
        "\xE1\x9E\xB4",  // U+17B4 Khmer Vowel Inherent AQ
        "\xE1\x9E\xB5",  // U+17B5 Khmer Vowel Inherent AA
        "\xE1\xA0\x8B",  // U+180B Mongolian FVS 1
        "\xE1\xA0\x8C",  // U+180C Mongolian FVS 2
        "\xE1\xA0\x8D",  // U+180D Mongolian FVS 3
        "\xE1\xA0\x8E",  // U+180E Mongolian Vowel Separator
        "\xE1\xA0\x8F",  // U+180F Mongolian FVS 4
    };
    for (const auto& tok : khmerMongolian) {
        const auto r = ui::sanitizeDisplayString("Km" + tok + "Mn");
        REQUIRE_EQ(r.text, std::string("KmMn"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }

    // Deprecated format controls (U+206A..U+206F) and unassigned U+2065.
    const std::vector<std::string> deprecatedFormat = {
        "\xE2\x81\xA5",  // U+2065 unassigned default-ignorable
        "\xE2\x81\xAA",  // U+206A Inhibit Symmetric Swapping
        "\xE2\x81\xAB",  // U+206B Activate Symmetric Swapping
        "\xE2\x81\xAC",  // U+206C Inhibit Arabic Form Shaping
        "\xE2\x81\xAD",  // U+206D Activate Arabic Form Shaping
        "\xE2\x81\xAE",  // U+206E National Digit Shapes
        "\xE2\x81\xAF",  // U+206F Nominal Digit Shapes
    };
    for (const auto& tok : deprecatedFormat) {
        const auto r = ui::sanitizeDisplayString("Dep" + tok + "Fmt");
        REQUIRE_EQ(r.text, std::string("DepFmt"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }

    // Specials (U+FFF0..U+FFFC), Braille Pattern Blank (U+2800), shorthand & musical formatting.
    const std::vector<std::string> extraBlankAndFormat = {
        "\xE2\xA0\x80",      // U+2800 Braille Pattern Blank
        "\xEF\xBF\xB0",      // U+FFF0 reserved default-ignorable
        "\xEF\xBF\xB8",      // U+FFF8 reserved default-ignorable
        "\xEF\xBF\xB9",      // U+FFF9 Interlinear Annotation Anchor
        "\xEF\xBF\xBA",      // U+FFFA Interlinear Annotation Separator
        "\xEF\xBF\xBB",      // U+FFFB Interlinear Annotation Terminator
        "\xEF\xBF\xBC",      // U+FFFC Object Replacement Character
        "\xF0\x9B\xB2\xA0",  // U+1BCA0 Shorthand Format Letter Overlap
        "\xF0\x9B\xB2\xA3",  // U+1BCA3 Shorthand Format Up Step
        "\xF0\x9D\x85\xB3",  // U+1D173 Musical Symbol Begin Beam
        "\xF0\x9D\x85\xBA",  // U+1D17A Musical Symbol End Phrase
    };
    for (const auto& tok : extraBlankAndFormat) {
        const auto r = ui::sanitizeDisplayString("Sp" + tok + "End");
        REQUIRE_EQ(r.text, std::string("SpEnd"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.wasModified);
    }
}

void testStackedCombiningMarks() {
    std::cout << "[5b] Testing stacked combining-mark cap (<= 3 per base)...\n";

    // Up to 3 combining marks per base character are preserved cleanly.
    {
        const std::string ok = "e\xCC\x81\xCC\x82\xCC\x83";  // e + 3 combining accents
        const auto r = ui::sanitizeDisplayString(ok);
        REQUIRE_EQ(r.text, ok);
        REQUIRE(!r.hadExcessCombiningMarks);
        REQUIRE(!r.wasModified);
    }

    // Separate base characters each with 3 combining marks both keep their 3 marks.
    {
        const std::string ok = "a\xCC\x81\xCC\x82\xCC\x83 b\xCC\x81\xCC\x82\xCC\x83";
        const auto r = ui::sanitizeDisplayString(ok);
        REQUIRE_EQ(r.text, ok);
        REQUIRE(!r.hadExcessCombiningMarks);
        REQUIRE(!r.wasModified);
    }

    // Unlimited Zalgo combining run capped at 3 per base and flagged.
    {
        std::string zalgo = "A";
        for (int i = 0; i < 12; ++i) {
            zalgo.append("\xCC\x81");  // U+0301 Combining Acute Accent
        }
        const auto r = ui::sanitizeDisplayString(zalgo);
        REQUIRE_EQ(r.text, std::string("A\xCC\x81\xCC\x81\xCC\x81"));
        REQUIRE(r.hadExcessCombiningMarks);
        REQUIRE(r.wasModified);
    }

    // Interleaved invisible characters (ZWSP) must NOT reset the combining-mark counter.
    {
        const std::string interleaved = "A\xCC\x81\xCC\x82\xE2\x80\x8B\xCC\x83\xCC\x84\xCC\x85";
        const auto r = ui::sanitizeDisplayString(interleaved);
        REQUIRE_EQ(r.text, std::string("A\xCC\x81\xCC\x82\xCC\x83"));
        REQUIRE(r.hadInvisible);
        REQUIRE(r.hadExcessCombiningMarks);
        REQUIRE(r.wasModified);
    }

    // Enclosing combining marks (Me: U+20DD Combining Enclosing Circle) are also capped at 3.
    {
        const std::string enclosing = "X\xE2\x83\x9D\xE2\x83\x9D\xE2\x83\x9D\xE2\x83\x9D\xE2\x83\x9D";
        const auto r = ui::sanitizeDisplayString(enclosing);
        REQUIRE_EQ(r.text, std::string("X\xE2\x83\x9D\xE2\x83\x9D\xE2\x83\x9D"));
        REQUIRE(r.hadExcessCombiningMarks);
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

        // CN made exclusively of invisible characters sanitizes to empty while preserving flags.
        const auto invCn = ui::extractCommonNameFromSubject("CN=\xE3\x85\xA4\xE2\x80\x8B,O=Org");
        REQUIRE(invCn.extractedCn);
        REQUIRE(invCn.displayName.empty());
        REQUIRE(invCn.sanitized.hadInvisible);
        REQUIRE(invCn.sanitized.wasModified);

        // Raw subject made exclusively of invisible characters sanitizes to empty with flags.
        const auto invRaw = ui::extractCommonNameFromSubject("\xE3\x85\xA4\xE2\xA0\x80\xE2\x80\x8B");
        REQUIRE(!invRaw.extractedCn);
        REQUIRE(invRaw.displayName.empty());
        REQUIRE(invRaw.sanitized.hadInvisible);
        REQUIRE(invRaw.sanitized.wasModified);
    }
}

}  // namespace

int main() {
    testCleanStrings();
    testInvalidUtf8();
    testControlsAndNewlines();
    testBidiControls();
    testInvisibleAndZeroWidth();
    testStackedCombiningMarks();
    testWhitespaceAndLengthCap();
    testMixedScripts();
    testRfc2253CommonNameExtraction();

    std::cout << "ALL SIGNATURE DISPLAY SANITIZER TESTS PASSED!\n";
    return 0;
}
