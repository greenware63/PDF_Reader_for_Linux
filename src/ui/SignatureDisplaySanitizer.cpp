#include "ui/SignatureDisplaySanitizer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <vector>

namespace ui {
namespace {

constexpr uint32_t kReplacementChar = 0xFFFDU;
constexpr uint32_t kHorizontalEllipsis = 0x2026U;

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

bool isCont(uint8_t b) noexcept {
    return (b & 0xC0U) == 0x80U;
}

// Strict RFC 3629 UTF-8 decoding with Unicode maximal-subpart ill-formed error recovery.
uint32_t decodeNextUtf8(std::string_view input, size_t& pos, bool& invalid) noexcept {
    invalid = false;
    const size_t n = input.size();
    const uint8_t b0 = static_cast<uint8_t>(input[pos]);

    if (b0 < 0x80U) {
        ++pos;
        return b0;
    }

    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (isCont(b1)) {
                pos += 2;
                return (static_cast<uint32_t>(b0 & 0x1FU) << 6U) | static_cast<uint32_t>(b1 & 0x3FU);
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    if (b0 >= 0xE0U && b0 <= 0xEFU) {
        const uint8_t b1Min = (b0 == 0xE0U) ? 0xA0U : 0x80U;
        const uint8_t b1Max = (b0 == 0xEDU) ? 0x9FU : 0xBFU;
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (b1 >= b1Min && b1 <= b1Max) {
                if (pos + 2 < n) {
                    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
                    if (isCont(b2)) {
                        pos += 3;
                        return (static_cast<uint32_t>(b0 & 0x0FU) << 12U) |
                               (static_cast<uint32_t>(b1 & 0x3FU) << 6U) |
                               static_cast<uint32_t>(b2 & 0x3FU);
                    }
                }
                // Maximal valid 2-byte prefix of an incomplete/broken 3-byte sequence.
                pos += 2;
                invalid = true;
                return kReplacementChar;
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    if (b0 >= 0xF0U && b0 <= 0xF4U) {
        const uint8_t b1Min = (b0 == 0xF0U) ? 0x90U : 0x80U;
        const uint8_t b1Max = (b0 == 0xF4U) ? 0x8FU : 0xBFU;
        if (pos + 1 < n) {
            const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
            if (b1 >= b1Min && b1 <= b1Max) {
                if (pos + 2 < n) {
                    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
                    if (isCont(b2)) {
                        if (pos + 3 < n) {
                            const uint8_t b3 = static_cast<uint8_t>(input[pos + 3]);
                            if (isCont(b3)) {
                                pos += 4;
                                return (static_cast<uint32_t>(b0 & 0x07U) << 18U) |
                                       (static_cast<uint32_t>(b1 & 0x3FU) << 12U) |
                                       (static_cast<uint32_t>(b2 & 0x3FU) << 6U) |
                                       static_cast<uint32_t>(b3 & 0x3FU);
                            }
                        }
                        pos += 3;
                        invalid = true;
                        return kReplacementChar;
                    }
                }
                pos += 2;
                invalid = true;
                return kReplacementChar;
            }
        }
        ++pos;
        invalid = true;
        return kReplacementChar;
    }

    ++pos;
    invalid = true;
    return kReplacementChar;
}

bool isBidiControl(uint32_t cp) noexcept {
    return (cp >= 0x202AU && cp <= 0x202EU) ||  // LRE, RLE, PDF, LRO, RLO
           (cp >= 0x2066U && cp <= 0x2069U) ||  // LRI, RLI, FSI, PDI
           cp == 0x200EU ||                     // LRM
           cp == 0x200FU ||                     // RLM
           cp == 0x061CU;                       // ALM
}

bool isInvisibleChar(uint32_t cp) noexcept {
    // Complete Unicode Default_Ignorable_Code_Point set (excluding bidi controls already
    // classified by isBidiControl: U+061C, U+200E..U+200F, U+202A..U+202E, U+2066..U+2069),
    // plus visually blank / replacement spoofing characters U+2800 (Braille Pattern Blank),
    // U+FFF9..U+FFFB (Interlinear Annotation anchors), and U+FFFC (Object Replacement Character).
    return cp == 0x00ADU ||                       // Soft Hyphen
           cp == 0x034FU ||                       // Combining Grapheme Joiner
           (cp >= 0x115FU && cp <= 0x1160U) ||    // Hangul Choseong/Jungseong Fillers
           (cp >= 0x17B4U && cp <= 0x17B5U) ||    // Khmer Vowel Inherent AQ / AA
           (cp >= 0x180BU && cp <= 0x180FU) ||    // Mongolian FVS 1-4 & Vowel Separator
           (cp >= 0x200BU && cp <= 0x200DU) ||    // ZWSP, ZWNJ, ZWJ
           (cp >= 0x2060U && cp <= 0x2065U) ||    // Word Joiner, invisible math, unassigned U+2065
           (cp >= 0x206AU && cp <= 0x206FU) ||    // Deprecated format controls
           cp == 0x2800U ||                       // Braille Pattern Blank
           cp == 0x3164U ||                       // Hangul Filler ("blank name")
           (cp >= 0xFE00U && cp <= 0xFE0FU) ||    // Variation Selectors 1-16
           cp == 0xFEFFU ||                       // BOM / ZWNBSP
           cp == 0xFFA0U ||                       // Halfwidth Hangul Filler
           (cp >= 0xFFF0U && cp <= 0xFFFCU) ||    // Reserved FFF0..FFF8, interlinear FFF9..FFFB, OBJ FFFC
           (cp >= 0x1BCA0U && cp <= 0x1BCA3U) ||  // Shorthand format controls
           (cp >= 0x1D173U && cp <= 0x1D17AU) ||  // Musical symbol formatting controls
           (cp >= 0xE0000U && cp <= 0xE0FFFU);    // Tag chars E0000..E00FF, VS17-256 E0100..E01EF, reserved
}

struct CodePointRange {
    uint32_t lo;
    uint32_t hi;
};

// Unicode 16.0 General Category Mn (Nonspacing_Mark) and Me (Enclosing_Mark), excluding
// Default_Ignorable code points already stripped by isInvisibleChar(). Sorted for binary search.
constexpr std::array<CodePointRange, 350> kCombiningMarkRanges = {{
    {0x0300U, 0x034EU}, {0x0350U, 0x036FU}, {0x0483U, 0x0489U}, {0x0591U, 0x05BDU},
    {0x05BFU, 0x05BFU}, {0x05C1U, 0x05C2U}, {0x05C4U, 0x05C5U}, {0x05C7U, 0x05C7U},
    {0x0610U, 0x061AU}, {0x064BU, 0x065FU}, {0x0670U, 0x0670U}, {0x06D6U, 0x06DCU},
    {0x06DFU, 0x06E4U}, {0x06E7U, 0x06E8U}, {0x06EAU, 0x06EDU}, {0x0711U, 0x0711U},
    {0x0730U, 0x074AU}, {0x07A6U, 0x07B0U}, {0x07EBU, 0x07F3U}, {0x07FDU, 0x07FDU},
    {0x0816U, 0x0819U}, {0x081BU, 0x0823U}, {0x0825U, 0x0827U}, {0x0829U, 0x082DU},
    {0x0859U, 0x085BU}, {0x0897U, 0x089FU}, {0x08CAU, 0x08E1U}, {0x08E3U, 0x0902U},
    {0x093AU, 0x093AU}, {0x093CU, 0x093CU}, {0x0941U, 0x0948U}, {0x094DU, 0x094DU},
    {0x0951U, 0x0957U}, {0x0962U, 0x0963U}, {0x0981U, 0x0981U}, {0x09BCU, 0x09BCU},
    {0x09C1U, 0x09C4U}, {0x09CDU, 0x09CDU}, {0x09E2U, 0x09E3U}, {0x09FEU, 0x09FEU},
    {0x0A01U, 0x0A02U}, {0x0A3CU, 0x0A3CU}, {0x0A41U, 0x0A42U}, {0x0A47U, 0x0A48U},
    {0x0A4BU, 0x0A4DU}, {0x0A51U, 0x0A51U}, {0x0A70U, 0x0A71U}, {0x0A75U, 0x0A75U},
    {0x0A81U, 0x0A82U}, {0x0ABCU, 0x0ABCU}, {0x0AC1U, 0x0AC5U}, {0x0AC7U, 0x0AC8U},
    {0x0ACDU, 0x0ACDU}, {0x0AE2U, 0x0AE3U}, {0x0AFAU, 0x0AFFU}, {0x0B01U, 0x0B01U},
    {0x0B3CU, 0x0B3CU}, {0x0B3FU, 0x0B3FU}, {0x0B41U, 0x0B44U}, {0x0B4DU, 0x0B4DU},
    {0x0B55U, 0x0B56U}, {0x0B62U, 0x0B63U}, {0x0B82U, 0x0B82U}, {0x0BC0U, 0x0BC0U},
    {0x0BCDU, 0x0BCDU}, {0x0C00U, 0x0C00U}, {0x0C04U, 0x0C04U}, {0x0C3CU, 0x0C3CU},
    {0x0C3EU, 0x0C40U}, {0x0C46U, 0x0C48U}, {0x0C4AU, 0x0C4DU}, {0x0C55U, 0x0C56U},
    {0x0C62U, 0x0C63U}, {0x0C81U, 0x0C81U}, {0x0CBCU, 0x0CBCU}, {0x0CBFU, 0x0CBFU},
    {0x0CC6U, 0x0CC6U}, {0x0CCCU, 0x0CCDU}, {0x0CE2U, 0x0CE3U}, {0x0D00U, 0x0D01U},
    {0x0D3BU, 0x0D3CU}, {0x0D41U, 0x0D44U}, {0x0D4DU, 0x0D4DU}, {0x0D62U, 0x0D63U},
    {0x0D81U, 0x0D81U}, {0x0DCAU, 0x0DCAU}, {0x0DD2U, 0x0DD4U}, {0x0DD6U, 0x0DD6U},
    {0x0E31U, 0x0E31U}, {0x0E34U, 0x0E3AU}, {0x0E47U, 0x0E4EU}, {0x0EB1U, 0x0EB1U},
    {0x0EB4U, 0x0EBCU}, {0x0EC8U, 0x0ECEU}, {0x0F18U, 0x0F19U}, {0x0F35U, 0x0F35U},
    {0x0F37U, 0x0F37U}, {0x0F39U, 0x0F39U}, {0x0F71U, 0x0F7EU}, {0x0F80U, 0x0F84U},
    {0x0F86U, 0x0F87U}, {0x0F8DU, 0x0F97U}, {0x0F99U, 0x0FBCU}, {0x0FC6U, 0x0FC6U},
    {0x102DU, 0x1030U}, {0x1032U, 0x1037U}, {0x1039U, 0x103AU}, {0x103DU, 0x103EU},
    {0x1058U, 0x1059U}, {0x105EU, 0x1060U}, {0x1071U, 0x1074U}, {0x1082U, 0x1082U},
    {0x1085U, 0x1086U}, {0x108DU, 0x108DU}, {0x109DU, 0x109DU}, {0x135DU, 0x135FU},
    {0x1712U, 0x1714U}, {0x1732U, 0x1733U}, {0x1752U, 0x1753U}, {0x1772U, 0x1773U},
    {0x17B7U, 0x17BDU}, {0x17C6U, 0x17C6U}, {0x17C9U, 0x17D3U}, {0x17DDU, 0x17DDU},
    {0x1885U, 0x1886U}, {0x18A9U, 0x18A9U}, {0x1920U, 0x1922U}, {0x1927U, 0x1928U},
    {0x1932U, 0x1932U}, {0x1939U, 0x193BU}, {0x1A17U, 0x1A18U}, {0x1A1BU, 0x1A1BU},
    {0x1A56U, 0x1A56U}, {0x1A58U, 0x1A5EU}, {0x1A60U, 0x1A60U}, {0x1A62U, 0x1A62U},
    {0x1A65U, 0x1A6CU}, {0x1A73U, 0x1A7CU}, {0x1A7FU, 0x1A7FU}, {0x1AB0U, 0x1ACEU},
    {0x1B00U, 0x1B03U}, {0x1B34U, 0x1B34U}, {0x1B36U, 0x1B3AU}, {0x1B3CU, 0x1B3CU},
    {0x1B42U, 0x1B42U}, {0x1B6BU, 0x1B73U}, {0x1B80U, 0x1B81U}, {0x1BA2U, 0x1BA5U},
    {0x1BA8U, 0x1BA9U}, {0x1BABU, 0x1BADU}, {0x1BE6U, 0x1BE6U}, {0x1BE8U, 0x1BE9U},
    {0x1BEDU, 0x1BEDU}, {0x1BEFU, 0x1BF1U}, {0x1C2CU, 0x1C33U}, {0x1C36U, 0x1C37U},
    {0x1CD0U, 0x1CD2U}, {0x1CD4U, 0x1CE0U}, {0x1CE2U, 0x1CE8U}, {0x1CEDU, 0x1CEDU},
    {0x1CF4U, 0x1CF4U}, {0x1CF8U, 0x1CF9U}, {0x1DC0U, 0x1DFFU}, {0x20D0U, 0x20F0U},
    {0x2CEFU, 0x2CF1U}, {0x2D7FU, 0x2D7FU}, {0x2DE0U, 0x2DFFU}, {0x302AU, 0x302DU},
    {0x3099U, 0x309AU}, {0xA66FU, 0xA672U}, {0xA674U, 0xA67DU}, {0xA69EU, 0xA69FU},
    {0xA6F0U, 0xA6F1U}, {0xA802U, 0xA802U}, {0xA806U, 0xA806U}, {0xA80BU, 0xA80BU},
    {0xA825U, 0xA826U}, {0xA82CU, 0xA82CU}, {0xA8C4U, 0xA8C5U}, {0xA8E0U, 0xA8F1U},
    {0xA8FFU, 0xA8FFU}, {0xA926U, 0xA92DU}, {0xA947U, 0xA951U}, {0xA980U, 0xA982U},
    {0xA9B3U, 0xA9B3U}, {0xA9B6U, 0xA9B9U}, {0xA9BCU, 0xA9BDU}, {0xA9E5U, 0xA9E5U},
    {0xAA29U, 0xAA2EU}, {0xAA31U, 0xAA32U}, {0xAA35U, 0xAA36U}, {0xAA43U, 0xAA43U},
    {0xAA4CU, 0xAA4CU}, {0xAA7CU, 0xAA7CU}, {0xAAB0U, 0xAAB0U}, {0xAAB2U, 0xAAB4U},
    {0xAAB7U, 0xAAB8U}, {0xAABEU, 0xAABFU}, {0xAAC1U, 0xAAC1U}, {0xAAECU, 0xAAEDU},
    {0xAAF6U, 0xAAF6U}, {0xABE5U, 0xABE5U}, {0xABE8U, 0xABE8U}, {0xABEDU, 0xABEDU},
    {0xFB1EU, 0xFB1EU}, {0xFE20U, 0xFE2FU}, {0x101FDU, 0x101FDU}, {0x102E0U, 0x102E0U},
    {0x10376U, 0x1037AU}, {0x10A01U, 0x10A03U}, {0x10A05U, 0x10A06U}, {0x10A0CU, 0x10A0FU},
    {0x10A38U, 0x10A3AU}, {0x10A3FU, 0x10A3FU}, {0x10AE5U, 0x10AE6U}, {0x10D24U, 0x10D27U},
    {0x10D69U, 0x10D6DU}, {0x10EABU, 0x10EACU}, {0x10EFCU, 0x10EFFU}, {0x10F46U, 0x10F50U},
    {0x10F82U, 0x10F85U}, {0x11001U, 0x11001U}, {0x11038U, 0x11046U}, {0x11070U, 0x11070U},
    {0x11073U, 0x11074U}, {0x1107FU, 0x11081U}, {0x110B3U, 0x110B6U}, {0x110B9U, 0x110BAU},
    {0x110C2U, 0x110C2U}, {0x11100U, 0x11102U}, {0x11127U, 0x1112BU}, {0x1112DU, 0x11134U},
    {0x11173U, 0x11173U}, {0x11180U, 0x11181U}, {0x111B6U, 0x111BEU}, {0x111C9U, 0x111CCU},
    {0x111CFU, 0x111CFU}, {0x1122FU, 0x11231U}, {0x11234U, 0x11234U}, {0x11236U, 0x11237U},
    {0x1123EU, 0x1123EU}, {0x11241U, 0x11241U}, {0x112DFU, 0x112DFU}, {0x112E3U, 0x112EAU},
    {0x11300U, 0x11301U}, {0x1133BU, 0x1133CU}, {0x11340U, 0x11340U}, {0x11366U, 0x1136CU},
    {0x11370U, 0x11374U}, {0x113BBU, 0x113C0U}, {0x113CEU, 0x113CEU}, {0x113D0U, 0x113D0U},
    {0x113D2U, 0x113D2U}, {0x113E1U, 0x113E2U}, {0x11438U, 0x1143FU}, {0x11442U, 0x11444U},
    {0x11446U, 0x11446U}, {0x1145EU, 0x1145EU}, {0x114B3U, 0x114B8U}, {0x114BAU, 0x114BAU},
    {0x114BFU, 0x114C0U}, {0x114C2U, 0x114C3U}, {0x115B2U, 0x115B5U}, {0x115BCU, 0x115BDU},
    {0x115BFU, 0x115C0U}, {0x115DCU, 0x115DDU}, {0x11633U, 0x1163AU}, {0x1163DU, 0x1163DU},
    {0x1163FU, 0x11640U}, {0x116ABU, 0x116ABU}, {0x116ADU, 0x116ADU}, {0x116B0U, 0x116B5U},
    {0x116B7U, 0x116B7U}, {0x1171DU, 0x1171DU}, {0x1171FU, 0x1171FU}, {0x11722U, 0x11725U},
    {0x11727U, 0x1172BU}, {0x1182FU, 0x11837U}, {0x11839U, 0x1183AU}, {0x1193BU, 0x1193CU},
    {0x1193EU, 0x1193EU}, {0x11943U, 0x11943U}, {0x119D4U, 0x119D7U}, {0x119DAU, 0x119DBU},
    {0x119E0U, 0x119E0U}, {0x11A01U, 0x11A0AU}, {0x11A33U, 0x11A38U}, {0x11A3BU, 0x11A3EU},
    {0x11A47U, 0x11A47U}, {0x11A51U, 0x11A56U}, {0x11A59U, 0x11A5BU}, {0x11A8AU, 0x11A96U},
    {0x11A98U, 0x11A99U}, {0x11C30U, 0x11C36U}, {0x11C38U, 0x11C3DU}, {0x11C3FU, 0x11C3FU},
    {0x11C92U, 0x11CA7U}, {0x11CAAU, 0x11CB0U}, {0x11CB2U, 0x11CB3U}, {0x11CB5U, 0x11CB6U},
    {0x11D31U, 0x11D36U}, {0x11D3AU, 0x11D3AU}, {0x11D3CU, 0x11D3DU}, {0x11D3FU, 0x11D45U},
    {0x11D47U, 0x11D47U}, {0x11D90U, 0x11D91U}, {0x11D95U, 0x11D95U}, {0x11D97U, 0x11D97U},
    {0x11EF3U, 0x11EF4U}, {0x11F00U, 0x11F01U}, {0x11F36U, 0x11F3AU}, {0x11F40U, 0x11F40U},
    {0x11F42U, 0x11F42U}, {0x11F5AU, 0x11F5AU}, {0x13440U, 0x13440U}, {0x13447U, 0x13455U},
    {0x1611EU, 0x16129U}, {0x1612DU, 0x1612FU}, {0x16AF0U, 0x16AF4U}, {0x16B30U, 0x16B36U},
    {0x16F4FU, 0x16F4FU}, {0x16F8FU, 0x16F92U}, {0x16FE4U, 0x16FE4U}, {0x1BC9DU, 0x1BC9EU},
    {0x1CF00U, 0x1CF2DU}, {0x1CF30U, 0x1CF46U}, {0x1D167U, 0x1D169U}, {0x1D17BU, 0x1D182U},
    {0x1D185U, 0x1D18BU}, {0x1D1AAU, 0x1D1ADU}, {0x1D242U, 0x1D244U}, {0x1DA00U, 0x1DA36U},
    {0x1DA3BU, 0x1DA6CU}, {0x1DA75U, 0x1DA75U}, {0x1DA84U, 0x1DA84U}, {0x1DA9BU, 0x1DA9FU},
    {0x1DAA1U, 0x1DAAFU}, {0x1E000U, 0x1E006U}, {0x1E008U, 0x1E018U}, {0x1E01BU, 0x1E021U},
    {0x1E023U, 0x1E024U}, {0x1E026U, 0x1E02AU}, {0x1E08FU, 0x1E08FU}, {0x1E130U, 0x1E136U},
    {0x1E2AEU, 0x1E2AEU}, {0x1E2ECU, 0x1E2EFU}, {0x1E4ECU, 0x1E4EFU}, {0x1E5EEU, 0x1E5EFU},
    {0x1E8D0U, 0x1E8D6U}, {0x1E944U, 0x1E94AU},
}};

bool isCombiningMark(uint32_t cp) noexcept {
    if (cp < 0x0300U) {
        return false;
    }
    const auto it = std::lower_bound(
        kCombiningMarkRanges.begin(), kCombiningMarkRanges.end(), cp,
        [](const CodePointRange& r, uint32_t val) { return r.hi < val; });
    return it != kCombiningMarkRanges.end() && cp >= it->lo && cp <= it->hi;
}

bool isLineBreakOrTabControl(uint32_t cp) noexcept {
    return cp == 0x0009U ||  // TAB
           cp == 0x000AU ||  // LF
           cp == 0x000BU ||  // VT
           cp == 0x000CU ||  // FF
           cp == 0x000DU ||  // CR
           cp == 0x0085U ||  // NEL (C1)
           cp == 0x2028U ||  // Unicode Line Separator
           cp == 0x2029U;    // Unicode Paragraph Separator
}

bool isOtherControl(uint32_t cp) noexcept {
    return cp <= 0x001FU || cp == 0x007FU || (cp >= 0x0080U && cp <= 0x009FU);
}

bool isDisplayWhitespace(uint32_t cp) noexcept {
    return cp == 0x0020U ||
           cp == 0x00A0U ||
           cp == 0x1680U ||
           (cp >= 0x2000U && cp <= 0x200AU) ||
           cp == 0x202FU ||
           cp == 0x205FU ||
           cp == 0x3000U;
}

bool isLatinLetter(uint32_t cp) noexcept {
    return (cp >= 0x0041U && cp <= 0x005AU) ||
           (cp >= 0x0061U && cp <= 0x007AU) ||
           (cp >= 0x00C0U && cp <= 0x00D6U) ||
           (cp >= 0x00D8U && cp <= 0x00F6U) ||
           (cp >= 0x00F8U && cp <= 0x024FU) ||
           (cp >= 0x1E00U && cp <= 0x1EFFU);
}

bool isCyrillicLetter(uint32_t cp) noexcept {
    return (cp >= 0x0400U && cp <= 0x052FU) ||
           (cp >= 0x2DE0U && cp <= 0x2DFFU) ||
           (cp >= 0xA640U && cp <= 0xA69FU) ||
           (cp >= 0x1C80U && cp <= 0x1C8FU);
}

bool isGreekLetter(uint32_t cp) noexcept {
    return (cp >= 0x0370U && cp <= 0x03FFU) ||
           (cp >= 0x1F00U && cp <= 0x1FFFU);
}

int hexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool isCnAttributeType(std::string_view attrType) noexcept {
    if (attrType == "2.5.4.3") {
        return true;
    }
    if (attrType.size() != 2) {
        return false;
    }
    const char c0 = static_cast<char>(std::toupper(static_cast<unsigned char>(attrType[0])));
    const char c1 = static_cast<char>(std::toupper(static_cast<unsigned char>(attrType[1])));
    return c0 == 'C' && c1 == 'N';
}

std::string_view trimAsciiSpaces(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

}  // namespace

SanitizedDisplayString sanitizeDisplayString(std::string_view rawUtf8, size_t maxCodePoints) {
    SanitizedDisplayString out{};
    std::vector<uint32_t> cleaned;
    cleaned.reserve(rawUtf8.size());

    bool hasLatin = false;
    bool hasCyrillic = false;
    bool hasGreek = false;
    bool pendingSpace = false;
    size_t combiningRun = 0;

    size_t pos = 0;
    while (pos < rawUtf8.size()) {
        bool invalid = false;
        const uint32_t cp = decodeNextUtf8(rawUtf8, pos, invalid);
        if (invalid) {
            out.hadInvalidUtf8 = true;
            out.wasModified = true;
            combiningRun = 0;
            if (pendingSpace && !cleaned.empty()) {
                cleaned.push_back(0x0020U);
            }
            pendingSpace = false;
            cleaned.push_back(kReplacementChar);
            continue;
        }

        if (isBidiControl(cp)) {
            out.hadBidi = true;
            out.wasModified = true;
            continue;
        }

        if (isInvisibleChar(cp)) {
            out.hadInvisible = true;
            out.wasModified = true;
            continue;
        }

        if (isLineBreakOrTabControl(cp)) {
            out.hadControls = true;
            out.wasModified = true;
            combiningRun = 0;
            pendingSpace = true;
            continue;
        }

        if (isOtherControl(cp)) {
            out.hadControls = true;
            out.wasModified = true;
            continue;
        }

        if (isDisplayWhitespace(cp)) {
            if (cp != 0x0020U) {
                out.wasModified = true;
            }
            combiningRun = 0;
            pendingSpace = true;
            continue;
        }

        if (isCombiningMark(cp)) {
            if (combiningRun >= kMaxCombiningMarksPerBase) {
                out.hadExcessCombiningMarks = true;
                out.wasModified = true;
                continue;
            }
            ++combiningRun;
            if (pendingSpace && !cleaned.empty()) {
                cleaned.push_back(0x0020U);
            }
            pendingSpace = false;
            cleaned.push_back(cp);
            continue;
        }

        combiningRun = 0;
        if (pendingSpace && !cleaned.empty()) {
            cleaned.push_back(0x0020U);
        }
        pendingSpace = false;

        if (isLatinLetter(cp)) {
            hasLatin = true;
        } else if (isCyrillicLetter(cp)) {
            hasCyrillic = true;
        } else if (isGreekLetter(cp)) {
            hasGreek = true;
        }

        cleaned.push_back(cp);
    }

    out.mixedScripts = hasLatin && (hasCyrillic || hasGreek);

    if (cleaned.size() > maxCodePoints) {
        out.truncated = true;
        out.wasModified = true;
        if (maxCodePoints == 0) {
            cleaned.clear();
        } else if (maxCodePoints == 1) {
            cleaned.assign(1, kHorizontalEllipsis);
        } else {
            cleaned.resize(maxCodePoints - 1);
            while (!cleaned.empty() && cleaned.back() == 0x0020U) {
                cleaned.pop_back();
            }
            cleaned.push_back(kHorizontalEllipsis);
        }
    }

    out.text.reserve(cleaned.size());
    for (uint32_t cp : cleaned) {
        appendUtf8(out.text, cp);
    }

    if (out.text != rawUtf8) {
        out.wasModified = true;
    }

    return out;
}

ExtractedCommonName extractCommonNameFromSubject(std::string_view rawSubjectUtf8, size_t maxCodePoints) {
    ExtractedCommonName result{};
    if (rawSubjectUtf8.empty()) {
        return result;
    }

    auto fallbackToFullSubject = [&]() -> ExtractedCommonName {
        ExtractedCommonName fb{};
        fb.extractedCn = false;
        fb.sanitized = sanitizeDisplayString(rawSubjectUtf8, maxCodePoints);
        fb.displayName = fb.sanitized.text;
        return fb;
    };

    std::vector<std::string> cnValues;
    size_t pos = 0;
    const size_t n = rawSubjectUtf8.size();

    while (pos < n) {
        while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
            ++pos;
        }
        if (pos >= n) {
            break;
        }

        // Parse attribute type up to '='.
        const size_t typeStart = pos;
        while (pos < n && rawSubjectUtf8[pos] != '=' &&
               rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
            ++pos;
        }
        if (pos >= n || rawSubjectUtf8[pos] != '=') {
            return fallbackToFullSubject();
        }
        const std::string_view attrType = trimAsciiSpaces(rawSubjectUtf8.substr(typeStart, pos - typeStart));
        if (attrType.empty()) {
            return fallbackToFullSubject();
        }

        ++pos;  // consume '='
        while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
            ++pos;
        }

        std::string value;
        bool parseOk = true;
        bool isBerHex = false;

        if (pos < n && rawSubjectUtf8[pos] == '#') {
            // Hex-encoded BER attribute value: advance to next unescaped separator; cannot decode CN directly.
            isBerHex = true;
            ++pos;
            while (pos < n && rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
                ++pos;
            }
        } else if (pos < n && rawSubjectUtf8[pos] == '"') {
            // Quoted RFC 1779 value.
            ++pos;
            bool closed = false;
            while (pos < n) {
                const char ch = rawSubjectUtf8[pos];
                if (ch == '"') {
                    ++pos;
                    closed = true;
                    break;
                }
                if (ch == '\\') {
                    if (pos + 1 >= n) {
                        parseOk = false;
                        break;
                    }
                    if (pos + 2 < n) {
                        const int hi = hexNibble(rawSubjectUtf8[pos + 1]);
                        const int lo = hexNibble(rawSubjectUtf8[pos + 2]);
                        if (hi >= 0 && lo >= 0) {
                            value.push_back(static_cast<char>((hi << 4) | lo));
                            pos += 3;
                            continue;
                        }
                    }
                    value.push_back(rawSubjectUtf8[pos + 1]);
                    pos += 2;
                    continue;
                }
                value.push_back(ch);
                ++pos;
            }
            if (!closed || !parseOk) {
                return fallbackToFullSubject();
            }
            while (pos < n && (rawSubjectUtf8[pos] == ' ' || rawSubjectUtf8[pos] == '\t')) {
                ++pos;
            }
            if (pos < n && rawSubjectUtf8[pos] != ',' && rawSubjectUtf8[pos] != '+') {
                return fallbackToFullSubject();
            }
        } else {
            // Standard RFC 2253 / OpenSSL oneline attribute value with backslash escapes.
            size_t minKeepLen = 0;
            while (pos < n) {
                const char ch = rawSubjectUtf8[pos];
                if (ch == ',' || ch == '+') {
                    break;
                }
                if (ch == '\\') {
                    if (pos + 1 >= n) {
                        return fallbackToFullSubject();
                    }
                    if (pos + 2 < n) {
                        const int hi = hexNibble(rawSubjectUtf8[pos + 1]);
                        const int lo = hexNibble(rawSubjectUtf8[pos + 2]);
                        if (hi >= 0 && lo >= 0) {
                            value.push_back(static_cast<char>((hi << 4) | lo));
                            minKeepLen = value.size();
                            pos += 3;
                            continue;
                        }
                    }
                    value.push_back(rawSubjectUtf8[pos + 1]);
                    minKeepLen = value.size();
                    pos += 2;
                    continue;
                }
                value.push_back(ch);
                ++pos;
            }
            // Trim unescaped trailing spaces/tabs before the RDN/AVA delimiter.
            while (value.size() > minKeepLen && (value.back() == ' ' || value.back() == '\t')) {
                value.pop_back();
            }
        }

        if (isCnAttributeType(attrType)) {
            if (isBerHex) {
                return fallbackToFullSubject();
            }
            cnValues.push_back(std::move(value));
        }

        if (pos < n) {
            if (rawSubjectUtf8[pos] == ',' || rawSubjectUtf8[pos] == '+') {
                ++pos;
                if (pos >= n) {
                    // Trailing separator with no following AVA -> malformed.
                    return fallbackToFullSubject();
                }
            } else {
                return fallbackToFullSubject();
            }
        }
    }

    if (cnValues.size() != 1) {
        return fallbackToFullSubject();
    }

    if (cnValues[0].empty()) {
        return fallbackToFullSubject();
    }

    SanitizedDisplayString sanCn = sanitizeDisplayString(cnValues[0], maxCodePoints);
    result.extractedCn = true;
    result.displayName = sanCn.text;
    result.sanitized = std::move(sanCn);
    return result;
}

}  // namespace ui
