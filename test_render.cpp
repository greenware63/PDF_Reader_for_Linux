#include <iostream>
#include <vector>
#include <fstream>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <thread>
#include <limits>
#include "engine/IDocument.h"
#include "engine/IPage.h"
#include "engine/PixelBuffer.h"
#include "layout/DocumentLayout.h"
#include "engine/PageText.h"
#include "engine/PdfiumDocument.h"
#include "engine/PdfiumPage.h"
#include "engine/FormFieldTypes.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include "engine/RenderWorker.h"
#include "engine/SearchTypes.h"
#include "engine/SearchText.h"
#include "engine/EditLog.h"
#include "engine/PageCrop.h"
#include "redact/Redaction.h"
#include <QTemporaryDir>
#include <QFile>
#include <sys/stat.h>
#include <mutex>
#include "ipc/IpcMessages.h"
#include <QCoreApplication>
#include <map>
#include <QString>
#include <fpdf_annot.h>
#include <fpdf_attachment.h>
#include <fpdf_doc.h>

// Generates a multi-page PDF fixture containing:
// Page 0: Portrait A4 (595 x 842 pt)
// Page 1: Landscape A4 (842 x 595 pt)
// Page 2: Rotated 90 degrees (/Rotate 90)
// Page 3: Cropped page (MediaBox [0 0 612 792], CropBox [50 50 550 700])
static void generateOutlinePdfFixture(const std::string& path, bool cyclicSibling = false,
                                      bool cyclicChildToParent = false) {
    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    auto addObj = [&](int num, const std::string& content) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(num) + " 0 obj\n" + content + "\nendobj\n";
    };

    // 1: Catalog with /Outlines
    addObj(1, "<< /Type /Catalog /Pages 2 0 R /Outlines 6 0 R >>");

    // 2: Pages
    addObj(2, "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 11 0 R 12 0 R] /Count 5 >>");

    // 3: Page 0
    addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");

    // 4: Page 1
    addObj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");

    // 5: Page 2
    addObj(5, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /CropBox [40 80 540 780] /Rotate 90 >>");

    // 6: Outlines root
    addObj(6, "<< /Type /Outlines /First 7 0 R /Last 10 0 R /Count 4 >>");

    // 7: Bookmark Chapter 1
    addObj(7, "<< /Title (Chapter 1) /Parent 6 0 R /Next 8 0 R /First 9 0 R /Last 9 0 R /Count 1 /Dest [3 0 R /Fit] >>");

    // 8: Bookmark Chapter 2
    addObj(8, "<< /Title (Chapter 2) /Parent 6 0 R /Prev 7 0 R /Next 10 0 R /Dest [5 0 R /XYZ 100 700 1] >>");

    // 9: Bookmark Section 1.1 (child of 7)
    addObj(9, cyclicChildToParent
                   ? "<< /Title (Section 1.1) /Parent 7 0 R /Next 7 0 R /Dest [3 0 R /Fit] >>"
                   : "<< /Title (Section 1.1) /Parent 7 0 R /Dest [3 0 R /Fit] >>");
    addObj(10, cyclicSibling
                   ? "<< /Title (Preface) /Parent 6 0 R /Prev 8 0 R /Next 7 0 R >>"
                   : "<< /Title (Preface) /Parent 6 0 R /Prev 8 0 R >>");
    addObj(11, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");
    addObj(12, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generatePageLabelsPdfFixture(const std::string& path) {
    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    auto addObj = [&](int num, const std::string& content) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(num) + " 0 obj\n" + content + "\nendobj\n";
    };

    // 1: Catalog with /PageLabels dictionary
    // Page 0..1: Roman lower (/r) -> "i", "ii"
    // Page 2..3: Decimal with prefix "A-" (/P (A-) /S /D) -> "A-1", "A-2"
    addObj(1, "<< /Type /Catalog /Pages 2 0 R /PageLabels << /Nums [ 0 << /S /r >> 2 << /P (A-) /S /D >> ] >> >>");

    // 2: Pages
    addObj(2, "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>");

    // 3: Page 0
    addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");
    // 4: Page 1
    addObj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");
    // 5: Page 2
    addObj(5, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");
    // 6: Page 3
    addObj(6, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>");

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 " + std::to_string(offsets.size() + 1) + "\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size " + std::to_string(offsets.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateMultiPageFixture(const std::string& path) {
    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>\nendobj\n";

    // Page 0: Portrait A4
    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 7 0 R >>\nendobj\n";

    // Page 1: Landscape A4
    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 842 595] /Contents 7 0 R >>\nendobj\n";

    // Page 2: Rotated 90 (MediaBox 595x842 rotated becomes 842x595)
    offsets.push_back(pdf.size());
    pdf += "5 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Rotate 90 /Contents 7 0 R >>\nendobj\n";

    // Page 3: Cropped page (CropBox 500 x 650 pt)
    offsets.push_back(pdf.size());
    pdf += "6 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /CropBox [50 50 550 700] /Contents 7 0 R >>\nendobj\n";

    // Shared simple content stream
    std::string contentStream = "0.5 0.5 0.5 rg 10 10 100 100 re f\n";
    offsets.push_back(pdf.size());
    pdf += "7 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n";
    pdf += contentStream;
    pdf += "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 8\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateComplexPdfFixture(const std::string& path) {
    std::string contentStream;

    // 1. Axial smooth shading gradient
    contentStream += "q /Sh1 sh Q\n";

    // 2. Diagonal crossing lines (kept below y=700)
    for (int i = 0; i < 25; ++i) {
        float r = static_cast<float>((i * 37) % 255) / 255.0f;
        float g = static_cast<float>((i * 73) % 255) / 255.0f;
        float b = static_cast<float>((i * 109) % 255) / 255.0f;
        float lineWidth = 1.0f + static_cast<float>(i % 5);
        contentStream += std::to_string(lineWidth) + " w " + std::to_string(r) + " " + std::to_string(g) + " " + std::to_string(b) + " RG\n";
        contentStream += "0 " + std::to_string(i * 25) + " m 595 " + std::to_string(700 - i * 25) + " l S\n";
        contentStream += std::to_string(i * 19) + " 0 m " + std::to_string(595 - i * 19) + " 700 l S\n";
    }

    // 3. Colored rectangular regions crossing 512px boundaries
    contentStream += "0.9 0.1 0.1 rg 50 100 500 550 re f\n";
    contentStream += "0.1 0.8 0.2 rg 100 150 400 450 re f\n";
    contentStream += "0.1 0.2 0.9 rg 150 200 300 350 re f\n";
    contentStream += "0.9 0.8 0.1 rg 200 250 200 250 re f\n";

    // 4. Clipped path crossing tile boundaries
    contentStream += "q 120 180 350 350 re W n 0.7 0.2 0.8 rg 0 0 595 700 re f Q\n";

    // 5. Semi-transparent overlay with ExtGState
    contentStream += "q /GS1 gs 0.2 0.8 0.7 rg 60 220 450 300 re f Q\n";

    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] "
           "/Resources << "
           "/ExtGState << /GS1 << /Type /ExtGState /ca 0.5 /CA 0.5 >> >> "
           "/Shading << /Sh1 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [60 150 400 450] "
           "/Function << /FunctionType 2 /Domain [0 1] /C0 [0.8 0.1 0.2] /C1 [0.1 0.3 0.9] /N 1 >> >> >> "
           ">> "
           "/Contents 4 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n";
    pdf += contentStream;
    pdf += "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 5\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateCornerColorPdfFixture(const std::string& path) {
    std::string contentStream;
    // White background for 400 x 600 pt page
    contentStream += "1.0 1.0 1.0 rg 0 0 400 600 re f\n";
    // Top-Left corner (x: 0..100, y: 500..600): Pure Red
    contentStream += "1.0 0.0 0.0 rg 0 500 100 100 re f\n";
    // Top-Right corner (x: 300..400, y: 500..600): Pure Green
    contentStream += "0.0 1.0 0.0 rg 300 500 100 100 re f\n";
    // Bottom-Right corner (x: 300..400, y: 0..100): Pure Blue
    contentStream += "0.0 0.0 1.0 rg 300 0 100 100 re f\n";
    // Bottom-Left corner (x: 0..100, y: 0..100): Pure Yellow (Red + Green)
    contentStream += "1.0 1.0 0.0 rg 0 0 100 100 re f\n";

    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 600] /Contents 4 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n";
    pdf += contentStream;
    pdf += "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 5\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateSubpixelPdfFixture(const std::string& path) {
    std::string contentStream;
    // White background
    contentStream += "1.0 1.0 1.0 rg 0 0 595 842 re f\n";
    // Pure blue box with fractional coordinates: x = 20.35 pt, y = 772.35 pt, w = 40 pt, h = 40 pt
    // Drawn as a path polygon so PDFium's sub-pixel anti-aliasing path rasterizer evaluates fractional edge coverage
    // on both the left vertical edge (x = 20.35 pt -> 610.5 px) and top horizontal edge (dist from top 29.65 pt -> 889.5 px)
    contentStream += "0.0 0.0 1.0 rg 20.35 772.35 m 60.35 772.351 l 60.35 812.351 l 20.351 812.35 l h f\n";

    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 4 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n";
    pdf += contentStream;
    pdf += "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 5\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateSupplementaryUnicodePdfFixture(const std::string& path) {
    std::string cmap =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Custom-ToUnicode def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n"
        "<0000> <FFFF>\n"
        "endcodespacerange\n"
        "5 beginbfchar\n"
        "<0001> <0041>\n"
        "<0002> <D83DDE00>\n"
        "<0003> <0042>\n"
        "<0004> <D83DDE80>\n"
        "<0005> <0043>\n"
        "endbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";

    std::string contentStream =
        "BT\n"
        "/F1 20 Tf\n"
        "72 700 Td\n"
        "<00010002000300040005> Tj\n"
        "ET\n";

    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 4 0 R >> >> /Contents 8 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /Helvetica-Custom /Encoding /Identity-H /DescendantFonts [5 0 R] /ToUnicode 7 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "5 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Helvetica-Custom /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /FontDescriptor 6 0 R /DW 1000 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "6 0 obj\n<< /Type /FontDescriptor /FontName /Helvetica-Custom /Flags 4 /FontBBox [-500 -500 2000 2000] /ItalicAngle 0 /Ascent 800 /Descent -200 /CapHeight 800 /StemV 80 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "7 0 obj\n<< /Length " + std::to_string(cmap.size()) + " >>\nstream\n" + cmap + "\nendstream\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "8 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n" + contentStream + "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 9\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}
static void generatePersianPdfFixture(const std::string& path) {
    std::string cmap =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Custom-Persian-ToUnicode def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n"
        "<0000> <FFFF>\n"
        "endcodespacerange\n"
        "9 beginbfchar\n"
        "<0001> <0646>\n"
        "<0002> <0627>\n"
        "<0003> <0647>\n"
        "<0004> <062C>\n"
        "<0005> <0020>\n"
        "<0006> <0645>\n"
        "<0007> <0627>\n"
        "<0008> <0644>\n"
        "<0009> <0633>\n"
        "endbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";

    std::string contentStream =
        "BT\n"
        "/F1 20 Tf\n"
        "100 700 Td\n"
        "<000100020003000400050006000700080009> Tj\n"
        "ET\n";

    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 4 0 R >> >> /Contents 8 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /Helvetica-Custom /Encoding /Identity-H /DescendantFonts [5 0 R] /ToUnicode 7 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "5 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Helvetica-Custom /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /FontDescriptor 6 0 R /DW 1000 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "6 0 obj\n<< /Type /FontDescriptor /FontName /Helvetica-Custom /Flags 4 /FontBBox [-500 -500 2000 2000] /ItalicAngle 0 /Ascent 800 /Descent -200 /CapHeight 800 /StemV 80 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "7 0 obj\n<< /Length " + std::to_string(cmap.size()) + " >>\nstream\n" + cmap + "\nendstream\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "8 0 obj\n<< /Length " + std::to_string(contentStream.size()) + " >>\nstream\n" + contentStream + "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 9\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static void generateTextPdfFixture(const std::string& path, const std::string& text = "Hello PDF World!") {
    std::string pdf;
    pdf += "%PDF-1.4\n";
    std::vector<size_t> offsets;

    offsets.push_back(pdf.size());
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>\nendobj\n";

    offsets.push_back(pdf.size());
    pdf += "4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n";

    std::string content = "BT\n/F1 24 Tf\n100 700 Td\n(" + text + ") Tj\nET\n";
    offsets.push_back(pdf.size());
    pdf += "5 0 obj\n<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream\nendobj\n";

    size_t xrefOffset = pdf.size();
    pdf += "xref\n0 6\n";
    pdf += "0000000000 65535 f \n";
    for (size_t off : offsets) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", off);
        pdf += buf;
    }
    pdf += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary);
    out.write(pdf.data(), pdf.size());
}

static int dumpCompatOutputs(const std::string& outDir, const std::string& samplePath, const std::string& workDir = "") {
    std::cout << "[COMPAT-DUMP] Generating external viewer compatibility fixtures in: " << outDir << std::endl;
    QDir dir(QString::fromStdString(outDir));
    dir.mkpath(QStringLiteral("."));

    std::string effWorkDir = workDir;
    if (effWorkDir.empty()) {
        effWorkDir = dir.filePath(QStringLiteral("../compat_work")).toStdString();
    }
    QDir wDir(QString::fromStdString(effWorkDir));
    wDir.mkpath(QStringLiteral("."));

    // 1. Annotated Save (Incremental & Full)
    {
        const std::string textFixture = QDir::temp().filePath(QStringLiteral("compat_temp_base.pdf")).toStdString();
        generateTextPdfFixture(textFixture, "External Compatibility Base Document");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(textFixture) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to load temp_base.pdf" << std::endl;
            QFile::remove(QString::fromStdString(textFixture));
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] dumpCompatOutputs: Page 0 is null" << std::endl;
            QFile::remove(QString::fromStdString(textFixture));
            return 1;
        }

        // Highlight
        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 0;
        hl.left = 80.0; hl.bottom = 680.0; hl.right = 350.0; hl.top = 720.0;
        hl.colorArgb = 0xFFFFFF00;
        hl.hasColor = true;
        hl.contents = QStringLiteral("Compatibility Highlight Note");
        hl.quadPoints.push_back({80.0, 720.0, 350.0, 720.0, 80.0, 680.0, 350.0, 680.0});
        page->addHighlightAnnotation(hl);

        // Sticky Note
        pdf::AnnotationItem note;
        note.subtype = pdf::AnnotationSubtype::Text;
        note.pageIndex = 0;
        note.left = 50.0; note.bottom = 600.0; note.right = 74.0; note.top = 624.0;
        note.colorArgb = 0xFFFFCC00;
        note.hasColor = true;
        note.contents = QStringLiteral("Sticky note text for external viewers");
        page->addTextAnnotation(note);

        const std::string annotPath = dir.filePath(QStringLiteral("compat_annotated_save.pdf")).toStdString();
#ifdef _WIN32
        int fd = ::_open(annotPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int fd = ::open(annotPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (fd < 0) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to open compat_annotated_save.pdf" << std::endl;
            QFile::remove(QString::fromStdString(textFixture));
            return 1;
        }
        uint64_t bytesWritten = 0;
        if (!doc->saveAsCopy(fd, true, bytesWritten, nullptr)) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to save compat_annotated_save.pdf" << std::endl;
#ifdef _WIN32
            ::_close(fd);
#else
            ::close(fd);
#endif
            QFile::remove(QString::fromStdString(textFixture));
            return 1;
        }
#ifdef _WIN32
        ::_close(fd);
#else
        ::close(fd);
#endif
        QFile::remove(QString::fromStdString(textFixture));
        std::cout << "  -> Generated: " << annotPath << " (" << bytesWritten << " bytes)" << std::endl;
    }

    // 2. Form-Filled Save & Flattened Export
    {
        // Resolve form_fields_test.pdf fixture
        QFileInfo sampleInfo(QString::fromStdString(samplePath));
        QString formFixture = sampleInfo.dir().filePath(QStringLiteral("tests/fixtures/form_fields_test.pdf"));
        if (!QFile::exists(formFixture)) {
            formFixture = QStringLiteral("tests/fixtures/form_fields_test.pdf");
        }
        if (!QFile::exists(formFixture)) {
            formFixture = QStringLiteral("../tests/fixtures/form_fields_test.pdf");
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(formFixture.toStdString()) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to load form fixture: " << formFixture.toStdString() << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] dumpCompatOutputs: Form page 0 is null" << std::endl;
            return 1;
        }

        // Fill in text field, toggle checkbox, and set choice combo
        page->setFormFieldText(QStringLiteral("name"), 0, QStringLiteral("CompatibilityTester"), {});
        page->toggleFormField(QStringLiteral("agree"), 0, true);
        page->setFormFieldChoice(QStringLiteral("country"), 0, {0}); // index 0 is Germany

        // Save incremental form
        const std::string formSavedPath = dir.filePath(QStringLiteral("compat_form_filled.pdf")).toStdString();
#ifdef _WIN32
        int fd = ::_open(formSavedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int fd = ::open(formSavedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (fd < 0) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to open compat_form_filled.pdf" << std::endl;
            return 1;
        }
        uint64_t bytesWritten = 0;
        if (!doc->saveAsCopy(fd, true, bytesWritten, nullptr)) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to save compat_form_filled.pdf" << std::endl;
#ifdef _WIN32
            ::_close(fd);
#else
            ::close(fd);
#endif
            return 1;
        }
#ifdef _WIN32
        ::_close(fd);
#else
        ::close(fd);
#endif
        std::cout << "  -> Generated: " << formSavedPath << " (" << bytesWritten << " bytes)" << std::endl;

        // Export Flattened Form from the saved document containing the updated field values
        auto savedDoc = pdf::createDocument();
        if (savedDoc->loadFromFile(formSavedPath) == pdf::DocumentError::None) {
            std::vector<uint8_t> flatBytes;
            if (savedDoc->extractPages(0, 0, flatBytes, true, pdf::FlattenMode::NormalDisplay) && !flatBytes.empty()) {
                const std::string flatPath = dir.filePath(QStringLiteral("compat_form_flattened.pdf")).toStdString();
                QFile flatFile(QString::fromStdString(flatPath));
                if (flatFile.open(QIODevice::WriteOnly)) {
                    flatFile.write(reinterpret_cast<const char*>(flatBytes.data()), static_cast<qint64>(flatBytes.size()));
                    flatFile.close();
                    std::cout << "  -> Generated: " << flatPath << " (" << flatBytes.size() << " bytes)" << std::endl;
                }
            }
        }
    }

    // 2b. Latin text appearance save and flatten outputs for independent engines
    {
        QFileInfo sampleInfo(QString::fromStdString(samplePath));
        QString fixturePath = sampleInfo.dir().filePath(QStringLiteral("tests/fixtures/forms_identity_and_topology.pdf"));
        if (!QFile::exists(fixturePath)) {
            fixturePath = QStringLiteral("tests/fixtures/forms_identity_and_topology.pdf");
        }
        if (!QFile::exists(fixturePath)) {
            fixturePath = QStringLiteral("../tests/fixtures/forms_identity_and_topology.pdf");
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(fixturePath.toStdString()) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to load appearance fixture: " << fixturePath.toStdString() << std::endl;
            return 1;
        }
        auto namePage = doc->getPage(0);
        auto notesPage = doc->getPage(1);
        if (!namePage || !notesPage ||
            !namePage->setFormFieldText(QStringLiteral("form1.name"), 0, QStringLiteral("LatinAppearanceName"), {}) ||
            !namePage->setFormFieldText(QStringLiteral("persian_name"), 0, QStringLiteral("ExternalPersianField"), {}) ||
            !notesPage->setFormFieldText(QStringLiteral("notes"), 0,
                                         QStringLiteral("First external line\rSecond external line"), {})) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to set appearance test values" << std::endl;
            return 1;
        }

        const std::string filledPath = dir.filePath(QStringLiteral("compat_form_appearances_filled.pdf")).toStdString();
#ifdef _WIN32
        int fd = ::_open(filledPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int fd = ::open(filledPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (fd < 0) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to open compat_form_appearances_filled.pdf" << std::endl;
            return 1;
        }
        uint64_t bytesWritten = 0;
        const bool saved = doc->saveAsCopy(fd, true, bytesWritten, nullptr) && bytesWritten > 0;
#ifdef _WIN32
        ::_close(fd);
#else
        ::close(fd);
#endif
        if (!saved) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to save appearance test PDF" << std::endl;
            return 1;
        }

        std::vector<uint8_t> flattened;
        if (!doc->extractPages(0, doc->pageCount() - 1, flattened, true, pdf::FlattenMode::NormalDisplay) ||
            flattened.empty()) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to flatten appearance test PDF" << std::endl;
            return 1;
        }
        const QString flattenedPath = dir.filePath(QStringLiteral("compat_form_appearances_flattened.pdf"));
        QFile flattenedFile(flattenedPath);
        if (!flattenedFile.open(QIODevice::WriteOnly) ||
            flattenedFile.write(reinterpret_cast<const char*>(flattened.data()),
                                static_cast<qint64>(flattened.size())) != static_cast<qint64>(flattened.size())) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to write flattened appearance test PDF" << std::endl;
            return 1;
        }
        flattenedFile.close();
        std::cout << "  -> Generated: " << filledPath << " and " << flattenedPath.toStdString() << std::endl;
    }

    // 3. Redacted Export
    {
        const std::string redactBase = wDir.filePath(QStringLiteral("compat_redacted_source.pdf")).toStdString();
        generateTextPdfFixture(redactBase, "Classified Canary Secret Keep This Safe Public Visible Content");

        QFile rf(QString::fromStdString(redactBase));
        if (rf.open(QIODevice::ReadOnly)) {
            QByteArray baseBytes = rf.readAll();
            rf.close();

            std::vector<pdf::redact::PageRedactions> redactions;
            pdf::redact::PageRedactions pr;
            pr.pageIndex = 0;
            // Redact "Classified Canary Secret" at top left
            pr.rects.push_back(pdf::redact::Rect{80.0, 680.0, 260.0, 720.0});
            redactions.push_back(pr);

            pdf::redact::Options opts;
            opts.dpi = 150.0;
            opts.edgeGrowPx = 1;
            auto result = pdf::redact::redactDocument(reinterpret_cast<const uint8_t*>(baseBytes.constData()),
                                                      static_cast<size_t>(baseBytes.size()),
                                                      "", redactions, opts);
            if (result.ok() && !result.pdf.empty()) {
                const std::string redactedOut = dir.filePath(QStringLiteral("compat_redacted_export.pdf")).toStdString();
                QFile outF(QString::fromStdString(redactedOut));
                if (outF.open(QIODevice::WriteOnly)) {
                    outF.write(reinterpret_cast<const char*>(result.pdf.data()), static_cast<qint64>(result.pdf.size()));
                    outF.close();
                    std::cout << "  -> Generated: " << redactedOut << " (" << result.pdf.size() << " bytes)" << std::endl;
                }
            } else {
                std::cerr << "[FAIL] dumpCompatOutputs: Redaction failed: " << result.message << std::endl;
                return 1;
            }
        } else {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to open redactBase: " << redactBase << std::endl;
            return 1;
        }
        // Preserved in workDir for test_output_compat.py pixel verification - do not delete early!
        std::cout << "  -> Preserved redaction source: " << redactBase << std::endl;
    }

    // 4. Organized & Merged Pages Outputs (T44, T49)
    {
        const QDir srcDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        const QString richPath = srcDir.filePath(QStringLiteral("tests/fixtures/page_org_rich.pdf"));
        const QString signedPath = srcDir.filePath(QStringLiteral("tests/fixtures/redaction/signed.pdf"));
        const QString mergeAPath = srcDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_a.pdf"));
        const QString mergeBPath = srcDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_b.pdf"));
        const QString mergeCPath = srcDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_c.pdf"));

        auto loadBytes = [](const QString& path) -> std::shared_ptr<const std::vector<uint8_t>> {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return nullptr;
            const QByteArray raw = f.readAll();
            return std::make_shared<std::vector<uint8_t>>(
                reinterpret_cast<const uint8_t*>(raw.constData()),
                reinterpret_cast<const uint8_t*>(raw.constData()) + raw.size());
        };

        auto runOrganizeToFile =
            [](pdf::IDocument& d,
               const std::vector<pdf::PageSpec>& specs,
               const pdf::OrganizeOptions& opts,
               const QString& outPath,
               const std::vector<std::shared_ptr<const std::vector<uint8_t>>>& secondaries = {},
               pdf::OrganizeResult* outRes = nullptr) -> bool {
            QFile outF(outPath);
            if (!outF.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            const auto res = d.organizePages(specs, outF.handle(), opts, nullptr, secondaries);
            outF.close();
            if (outRes) *outRes = res;
            return res.status == pdf::OrganizeStatus::Ok && res.bytesWritten > 0;
        };

        auto docRich = pdf::createDocument();
        if (docRich->loadFromFile(richPath.toStdString()) != pdf::DocumentError::None ||
            !runOrganizeToFile(*docRich, {{3, 90}, {1, 180}, {0, 0}}, {},
                               dir.filePath(QStringLiteral("compat_organized_pages.pdf")))) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to generate compat_organized_pages.pdf" << std::endl;
            return 1;
        }

        auto docSigned = pdf::createDocument();
        pdf::OrganizeOptions sigOpts;
        sigOpts.allowInvalidateSignatures = true;
        if (docSigned->loadFromFile(signedPath.toStdString()) != pdf::DocumentError::None ||
            !runOrganizeToFile(*docSigned, {{0, 90}}, sigOpts,
                               dir.filePath(QStringLiteral("compat_organized_signed.pdf")))) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to generate compat_organized_signed.pdf" << std::endl;
            return 1;
        }

        auto docA = pdf::createDocument();
        auto bufB = loadBytes(mergeBPath);
        auto bufC = loadBytes(mergeCPath);
        if (docA->loadFromFile(mergeAPath.toStdString()) != pdf::DocumentError::None || !bufB || !bufC) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to load merge fixtures" << std::endl;
            return 1;
        }

        pdf::OrganizeResult merge2Res;
        if (!runOrganizeToFile(*docA,
                               {{1, 0, 1}, {0, 0, 0}, {0, 90, 1}, {2, 180, 0}, {2, 0, 1}},
                               {},
                               dir.filePath(QStringLiteral("compat_merged_2docs.pdf")),
                               {bufB},
                               &merge2Res) ||
            merge2Res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
            !merge2Res.secondaryCatalogDropped) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to generate compat_merged_2docs.pdf" << std::endl;
            return 1;
        }

        pdf::OrganizeResult merge3Res;
        if (!runOrganizeToFile(*docA,
                               {{1, 0, 2}, {2, 0, 1}, {0, 0, 1}, {0, 90, 2}},
                               {},
                               dir.filePath(QStringLiteral("compat_merged_3docs_fresh.pdf")),
                               {bufB, bufC},
                               &merge3Res) ||
            merge3Res.outputPath != pdf::OrganizeOutputPath::FreshCreate ||
            !merge3Res.secondaryCatalogDropped) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to generate compat_merged_3docs_fresh.pdf" << std::endl;
            return 1;
        }

        std::cout << "  -> Generated: compat_organized_pages.pdf, compat_organized_signed.pdf, "
                     "compat_merged_2docs.pdf, and compat_merged_3docs_fresh.pdf" << std::endl;
    }

    // 5. Persistent Single-Page Crop + Rotate Incremental Save (T53b)
    {
        const std::string cropSrc = wDir.filePath(QStringLiteral("compat_cropped_rotated_src.pdf")).toStdString();
        generateTextPdfFixture(cropSrc, "Crop Rotate Visible Content Outside Stays In File");
        auto docCrop = pdf::createDocument();
        if (docCrop->loadFromFile(cropSrc) != pdf::DocumentError::None ||
            !docCrop->setPageCropBox(0, pdf::PageRect{50.0, 100.0, 350.0, 500.0}) ||
            !docCrop->setPageRotation(0, 90)) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to crop/rotate compat fixture" << std::endl;
            return 1;
        }
        const std::string cropOut = dir.filePath(QStringLiteral("compat_cropped_rotated.pdf")).toStdString();
#ifdef _WIN32
        int cfd = ::_open(cropOut.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int cfd = ::open(cropOut.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
#endif
        if (cfd < 0) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to open compat_cropped_rotated.pdf" << std::endl;
            return 1;
        }
        uint64_t cw = 0;
        const bool saved = docCrop->saveAsCopy(cfd, true, cw);
#ifdef _WIN32
        ::_close(cfd);
#else
        ::close(cfd);
#endif
        if (!saved || cw == 0) {
            std::cerr << "[FAIL] dumpCompatOutputs: Failed to save compat_cropped_rotated.pdf" << std::endl;
            return 1;
        }
        std::cout << "  -> Generated: " << cropOut << " (" << cw << " bytes)" << std::endl;
    }

    std::cout << "[COMPAT-DUMP] All compatibility outputs successfully produced." << std::endl;
    return 0;
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);

    // Support --dump-compat-outputs <out-dir> [sample-path] [work-dir]
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--dump-compat-outputs") {
            std::string outDir = (i + 1 < argc) ? argv[i + 1] : ".";
            std::string sample = (i + 2 < argc) ? argv[i + 2] : "sample.pdf";
            std::string workDir = (i + 3 < argc) ? argv[i + 3] : "";
            return dumpCompatOutputs(outDir, sample, workDir);
        }
    }

    std::cout << "========================================" << std::endl;
    std::cout << " Running PDF Reader Engine Test Suite   " << std::endl;
    std::cout << "========================================" << std::endl;

    auto doc = pdf::createDocument();
    if (!doc) {
        std::cerr << "[FAIL] Failed to create IDocument instance" << std::endl;
        return 1;
    }

    // Test 1: Non-existent file error handling
    std::cout << "[TEST 1] Testing non-existent file handling..." << std::endl;
    auto err1 = doc->loadFromFile("non_existent_file_xyz_12345.pdf");
    if (err1 == pdf::DocumentError::None) {
        std::cerr << "[FAIL] Expected error on non-existent file, got None" << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: correctly reported FileNotFound." << std::endl;

    // Test 2: Empty memory buffer handling
    std::cout << "[TEST 2] Testing empty memory buffer handling..." << std::endl;
    auto err2 = doc->loadFromMemory(nullptr, 0);
    if (err2 == pdf::DocumentError::None) {
        std::cerr << "[FAIL] Expected error on null memory buffer, got None" << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: correctly rejected empty buffer." << std::endl;

    // Test 3: Garbage bytes in memory handling
    std::cout << "[TEST 3] Testing garbage bytes in memory..." << std::endl;
    const uint8_t garbage[] = { 0x01, 0x02, 0x03, 0x04, 0xDE, 0xAD, 0xBE, 0xEF };
    auto err3 = doc->loadFromMemory(garbage, sizeof(garbage));
    if (err3 == pdf::DocumentError::None) {
        std::cerr << "[FAIL] Expected error on garbage memory buffer, got None" << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: correctly rejected garbage bytes as InvalidFormat." << std::endl;

    // Test 4: Open valid document
    std::string samplePath = (argc > 1) ? argv[1] : "sample.pdf";
    std::cout << "[TEST 4] Loading valid PDF: " << samplePath << std::endl;
    auto err4 = doc->loadFromFile(samplePath);
    if (err4 != pdf::DocumentError::None) {
        std::cerr << "[FAIL] Failed to load sample PDF: " << static_cast<int>(err4) << std::endl;
        return 1;
    }

    int pageCount = doc->pageCount();
    if (pageCount <= 0) {
        std::cerr << "[FAIL] Expected at least 1 page, got " << pageCount << std::endl;
        return 1;
    }
    std::cout << "  -> Document has " << pageCount << " page(s)." << std::endl;

    // Test 5: Verify non-destructive load failure
    std::cout << "[TEST 5] Testing non-destructive loading..." << std::endl;
    auto err5 = doc->loadFromFile("non_existent_dummy_fail.pdf");
    if (err5 == pdf::DocumentError::None) {
        std::cerr << "[FAIL] Non-destructive test failed: expected error on missing file" << std::endl;
        return 1;
    }
    if (doc->pageCount() != pageCount) {
        std::cerr << "[FAIL] Document state was corrupted/cleared after failed load attempt" << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: document preserved after failed load attempt." << std::endl;

    // Test 6: Page retrieval & rendering
    std::cout << "[TEST 6] Retrieving and rendering page 0..." << std::endl;
    auto page0 = doc->getPage(0);
    if (!page0) {
        std::cerr << "[FAIL] Failed to load page 0" << std::endl;
        return 1;
    }

    std::cout << "  -> Page 0 points: " << page0->widthPoints() << " x " << page0->heightPoints() << std::endl;
    if (page0->widthPoints() <= 0 || page0->heightPoints() <= 0) {
        std::cerr << "[FAIL] Invalid page dimensions" << std::endl;
        return 1;
    }

    // Render at 2.0x scale (144 DPI equivalent)
    pdf::PixelBuffer buffer = page0->renderWholePage(2.0, 1.0);
    if (!buffer.isValid() || buffer.data() == nullptr) {
        std::cerr << "[FAIL] Rendered pixel buffer is invalid or null" << std::endl;
        return 1;
    }
    std::cout << "  -> Rendered bitmap size: " << buffer.width() << " x " << buffer.height() << std::endl;

    // Test 7: Verify non-white pixel content
    std::cout << "[TEST 7] Checking rendered pixels for non-white content..." << std::endl;
    bool hasNonWhite = false;
    const uint8_t* scan = buffer.data();
    for (int y = 0; y < buffer.height(); ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(scan + y * buffer.stride());
        for (int x = 0; x < buffer.width(); ++x) {
            uint32_t pixel = row[x];
            // Format is BGRx (or BGRA)
            uint8_t b = pixel & 0xFF;
            uint8_t g = (pixel >> 8) & 0xFF;
            uint8_t r = (pixel >> 16) & 0xFF;
            if (r < 250 || g < 250 || b < 250) {
                hasNonWhite = true;
                break;
            }
        }
        if (hasNonWhite) break;
    }

    if (!hasNonWhite) {
        std::cerr << "[FAIL] Rendered page appears completely white/blank!" << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: Non-white glyph/graphic pixels successfully detected." << std::endl;

    // Test 8: Memory lifetime tied to document handle
    std::cout << "[TEST 8] Testing in-memory loaded document lifetime tied to handle..." << std::endl;
    {
        std::ifstream file(samplePath, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            std::cerr << "[FAIL] Could not open " << samplePath << " for memory test" << std::endl;
            return 1;
        }
        std::streamsize size = file.tellg();
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> localMem(size);
        if (!file.read(reinterpret_cast<char*>(localMem.data()), size)) {
            std::cerr << "[FAIL] Failed to read " << samplePath << " into memory" << std::endl;
            return 1;
        }

        auto memDoc = pdf::createDocument();
        if (memDoc->loadFromMemory(localMem.data(), localMem.size()) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load document from memory" << std::endl;
            return 1;
        }
        // Destroy the source vector immediately
        localMem.clear();
        localMem.shrink_to_fit();

        auto memPage = memDoc->getPage(0);
        if (!memPage) {
            std::cerr << "[FAIL] Failed to acquire page from memory document" << std::endl;
            return 1;
        }

        // Close document explicitly while keeping page reference alive
        memDoc->close();

        // Render from page whose document was closed; buffer must remain valid due to shared lifetime
        pdf::PixelBuffer testBuf = memPage->renderWholePage(1.0, 1.0);
        if (!testBuf.isValid() || testBuf.width() <= 0) {
            std::cerr << "[FAIL] Render failed from page after doc->close()" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: in-memory document remained safe and readable after doc->close()." << std::endl;
    }

    // Test 9: renderWholePage clamping & renderTile dimension limits
    std::cout << "[TEST 9] Testing renderWholePage caps and renderTile dimension guards..." << std::endl;
    {
        // 15x zoom at 2x DPR = 30x total factor
        // A4 (595x842) * 30 = 17,850 x 25,260 (exceeds 8192px and 16MP)
        pdf::PixelBuffer clampedBuf = page0->renderWholePage(15.0, 2.0);
        if (!clampedBuf.isValid()) {
            std::cerr << "[FAIL] Whole page render failed completely under extreme zoom" << std::endl;
            return 1;
        }
        if (clampedBuf.width() > 8192 || clampedBuf.height() > 8192) {
            std::cerr << "[FAIL] Clamped buffer exceeded 8192px limit: " 
                      << clampedBuf.width() << "x" << clampedBuf.height() << std::endl;
            return 1;
        }
        int64_t totalMP = static_cast<int64_t>(clampedBuf.width()) * clampedBuf.height();
        if (totalMP > 16777216) {
            std::cerr << "[FAIL] Clamped buffer exceeded 16MP limit: " << totalMP << " px" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: Oversized whole page clamped safely to " 
                  << clampedBuf.width() << " x " << clampedBuf.height() << " px." << std::endl;

        // Verify uncapped getPixelDimensions for tiling
        int fullW = 0, fullH = 0;
        page0->getPixelDimensions(15.0, 2.0, fullW, fullH);
        if (fullW != 17850 || fullH != 25260) {
            std::cerr << "[FAIL] getPixelDimensions unexpectedly clamped: " << fullW << "x" << fullH << std::endl;
            return 1;
        }

        // Test renderTile dimension guards: reject tiles > 4096px or > 16MP
        pdf::PixelBuffer oversizedTile1 = page0->renderTile({0, 0, 5000, 100}, 1.0, 1.0);
        if (oversizedTile1.isValid()) {
            std::cerr << "[FAIL] renderTile should have rejected tile with width > 4096px" << std::endl;
            return 1;
        }
        pdf::PixelBuffer oversizedTile2 = page0->renderTile({0, 0, 4096, 4097}, 1.0, 1.0);
        if (oversizedTile2.isValid()) {
            std::cerr << "[FAIL] renderTile should have rejected tile with area > 16MP" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: Oversized tile requests (>4096px or >16MP) safely rejected." << std::endl;
    }

    // Test 10: Reload document while holding page reference
    std::cout << "[TEST 10] Testing document reload while holding previous page reference..." << std::endl;
    {
        auto reloadDoc = pdf::createDocument();
        reloadDoc->loadFromFile(samplePath);
        auto pageBeforeReload = reloadDoc->getPage(0);
        if (!pageBeforeReload) {
            std::cerr << "[FAIL] Failed to get initial page before reload" << std::endl;
            return 1;
        }

        // Reload document to different state or same file
        reloadDoc->loadFromFile(samplePath);

        // Access old page - must not crash or read dangling memory
        pdf::PixelBuffer oldPageBuf = pageBeforeReload->renderWholePage(1.0, 1.0);
        if (!oldPageBuf.isValid() || oldPageBuf.width() <= 0) {
            std::cerr << "[FAIL] Old page reference invalidated prematurely after reload" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: retained page from earlier load remained safely accessible." << std::endl;
    }

    // Test 11: Multi-Page IDocument::pageSizePoints cross-check with DocumentLayout and Engine
    std::cout << "[TEST 11] Testing IDocument::pageSizePoints cross-check with DocumentLayout and Engine (Portrait, Landscape, Rotated, Cropped)..." << std::endl;
    {
        std::string multiPagePath = "multi_page_fixture.pdf";
        generateMultiPageFixture(multiPagePath);

        auto multiDoc = pdf::createDocument();
        if (multiDoc->loadFromFile(multiPagePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load multi-page fixture" << std::endl;
            return 1;
        }
        if (multiDoc->pageCount() != 4) {
            std::cerr << "[FAIL] Expected 4 pages in multi-page fixture, got " << multiDoc->pageCount() << std::endl;
            return 1;
        }

        const std::vector<std::pair<double, double>> expectedSizes = {
            {595.0, 842.0}, // Page 0: Portrait A4
            {842.0, 595.0}, // Page 1: Landscape A4
            {842.0, 595.0}, // Page 2: Rotated 90 degrees (/Rotate 90)
            {500.0, 650.0}  // Page 3: Cropped page (CropBox 500x650)
        };

        constexpr double TEST_SCALE = 1.3333333333333333;
        constexpr double TEST_DPR = 1.75;

        std::vector<std::pair<double, double>> layoutPageSizes;

        for (int p = 0; p < multiDoc->pageCount(); ++p) {
            auto [docW, docH] = multiDoc->pageSizePoints(p);
            if (docW <= 0.0 || docH <= 0.0) {
                std::cerr << "[FAIL] multiDoc->pageSizePoints failed for page " << p << std::endl;
                return 1;
            }

            // Explicitly assert expected point dimensions
            if (std::abs(docW - expectedSizes[p].first) > 1e-3 || std::abs(docH - expectedSizes[p].second) > 1e-3) {
                std::cerr << "[FAIL] Page " << p << " point dimensions incorrect: Expected ("
                          << expectedSizes[p].first << "x" << expectedSizes[p].second 
                          << "), Got (" << docW << "x" << docH << ")" << std::endl;
                return 1;
            }

            auto pageObj = multiDoc->getPage(p);
            if (!pageObj) {
                std::cerr << "[FAIL] Failed to open page " << p << std::endl;
                return 1;
            }

            double pageW = pageObj->widthPoints();
            double pageH = pageObj->heightPoints();

            if (std::abs(docW - pageW) > 1e-4 || std::abs(docH - pageH) > 1e-4) {
                std::cerr << "[FAIL] Page " << p << " mismatch between IDocument::pageSizePoints ("
                          << docW << "x" << docH << ") and IPage (" << pageW << "x" << pageH << ")" << std::endl;
                return 1;
            }

            int enginePixW = 0, enginePixH = 0;
            pageObj->getPixelDimensions(TEST_SCALE, TEST_DPR, enginePixW, enginePixH);

            int helperPixW = 0, helperPixH = 0;
            layout::computePagePixelDimensions(docW, docH, TEST_SCALE, TEST_DPR, helperPixW, helperPixH);

            if (enginePixW != helperPixW || enginePixH != helperPixH) {
                std::cerr << "[FAIL] Page " << p << " pixel dimension mismatch: Engine=(" 
                          << enginePixW << "x" << enginePixH << ") vs Helper=(" 
                          << helperPixW << "x" << helperPixH << ")" << std::endl;
                return 1;
            }

            layoutPageSizes.push_back({docW, docH});
        }

        // Feed sizes through DocumentLayout and verify layout page dimensions
        layout::DocumentLayout docLayout;
        docLayout.setPageSizes(layoutPageSizes);
        docLayout.updateLayout(TEST_SCALE, TEST_DPR, 1920);

        for (int p = 0; p < multiDoc->pageCount(); ++p) {
            const auto& pl = docLayout.getPageLayout(p);
            auto pageObj = multiDoc->getPage(p);
            int enginePixW = 0, enginePixH = 0;
            pageObj->getPixelDimensions(TEST_SCALE, TEST_DPR, enginePixW, enginePixH);

            if (pl.widthPixel != enginePixW || pl.heightPixel != enginePixH) {
                std::cerr << "[FAIL] Page " << p << " layout mismatch: DocumentLayout=(" 
                          << pl.widthPixel << "x" << pl.heightPixel << ") vs Engine=(" 
                          << enginePixW << "x" << enginePixH << ")" << std::endl;
                return 1;
            }
        }

        std::cout << "  -> Passed: Exact expected point dimensions asserted and DocumentLayout verified with Engine across Portrait, Landscape, Rotated 90, and Cropped pages." << std::endl;
    }

    // Test 12: Complex Fixture Tile Stitching with Spatial Diagnostics
    std::cout << "[TEST 12] Testing Tile Stitching on Complex Fixture (Gradients, Clips, Alpha, Crossing Vectors)..." << std::endl;
    std::string complexFixturePath = "complex_fixture.pdf";
    generateComplexPdfFixture(complexFixturePath);

    auto complexDoc = pdf::createDocument();
    if (complexDoc->loadFromFile(complexFixturePath) != pdf::DocumentError::None) {
        std::cerr << "[FAIL] Failed to load complex fixture PDF" << std::endl;
        return 1;
    }
    auto complexPage = complexDoc->getPage(0);
    if (!complexPage) {
        std::cerr << "[FAIL] Failed to acquire page from complex fixture" << std::endl;
        return 1;
    }

    const double testScale = 1.333333; // 100% desktop scale
    const double testDpr = 1.5;        // Fractional DPR
    int fullW = 0, fullH = 0;
    complexPage->getPixelDimensions(testScale, testDpr, fullW, fullH);

    // Reference whole-page render via unconstrained tile call
    pdf::PixelBuffer fullPageBuf = complexPage->renderTile({0, 0, fullW, fullH}, testScale, testDpr);
    if (!fullPageBuf.isValid() || fullPageBuf.width() != fullW || fullPageBuf.height() != fullH) {
        std::cerr << "[FAIL] Failed reference tile render for complex fixture" << std::endl;
        return 1;
    }

    // Standard 512x512 grid stitch
    constexpr int TILE_SIZE = 512;
    pdf::PixelBuffer stitchedBuf = pdf::PixelBuffer::allocate(fullW, fullH);
    int tilesX = (fullW + TILE_SIZE - 1) / TILE_SIZE;
    int tilesY = (fullH + TILE_SIZE - 1) / TILE_SIZE;

    for (int ty = 0; ty < tilesY; ++ty) {
        for (int tx = 0; tx < tilesX; ++tx) {
            int x = tx * TILE_SIZE;
            int y = ty * TILE_SIZE;
            int tw = std::min(TILE_SIZE, fullW - x);
            int th = std::min(TILE_SIZE, fullH - y);

            pdf::PixelBuffer tile = complexPage->renderTile({x, y, tw, th}, testScale, testDpr);
            if (!tile.isValid() || tile.width() != tw || tile.height() != th) {
                std::cerr << "[FAIL] Failed rendering tile at (" << x << ", " << y << ")" << std::endl;
                return 1;
            }

            for (int r = 0; r < th; ++r) {
                const uint8_t* srcRow = tile.data() + r * tile.stride();
                uint8_t* dstRow = stitchedBuf.data() + (y + r) * stitchedBuf.stride() + x * 4;
                std::memcpy(dstRow, srcRow, tw * 4);
            }
        }
    }
    std::cout << "  -> Stitched " << (tilesX * tilesY) << " standard tiles across gradients, clips, vectors." << std::endl;

    // Compare with spatial boundary categorisation
    int diffBytes = 0;
    int maxDiff = 0;
    int boundaryDiffBytes = 0;
    int interiorDiffBytes = 0;

    for (int y = 0; y < fullH; ++y) {
        const uint8_t* fullRow = fullPageBuf.data() + y * fullPageBuf.stride();
        const uint8_t* stitchRow = stitchedBuf.data() + y * stitchedBuf.stride();
        bool isBoundaryRow = (y % TILE_SIZE == 0) || ((y + 1) % TILE_SIZE == 0);

        for (int b = 0; b < fullW * 4; ++b) {
            int d = std::abs(static_cast<int>(fullRow[b]) - static_cast<int>(stitchRow[b]));
            if (d > 0) {
                ++diffBytes;
                if (d > maxDiff) maxDiff = d;

                int px = b / 4;
                bool isBoundaryCol = (px % TILE_SIZE == 0) || ((px + 1) % TILE_SIZE == 0);
                if (isBoundaryRow || isBoundaryCol) {
                    ++boundaryDiffBytes;
                } else {
                    ++interiorDiffBytes;
                }
            }
        }
    }

    std::cout << "  [STANDARD GRID DIAGNOSTIC]\n"
              << "     Total differing bytes: " << diffBytes << " / " << (fullW * fullH * 4) 
              << " (" << (100.0 * diffBytes / (fullW * fullH * 4)) << "%)\n"
              << "     Boundary diffs: " << boundaryDiffBytes << " bytes\n"
              << "     Interior diffs: " << interiorDiffBytes << " bytes\n"
              << "     Max byte delta: " << maxDiff << " / 255" << std::endl;

    // Shifted grid test (origin offset by 37px)
    std::cout << "  -> Running 37px shifted grid test to verify noise does not follow tile seams..." << std::endl;
    pdf::PixelBuffer shiftedStitchedBuf = pdf::PixelBuffer::allocate(fullW, fullH);
    constexpr int SHIFT = 37;
    int y = 0;
    while (y < fullH) {
        int th = (y == 0) ? SHIFT : std::min(TILE_SIZE, fullH - y);
        int x = 0;
        while (x < fullW) {
            int tw = (x == 0) ? SHIFT : std::min(TILE_SIZE, fullW - x);
            pdf::PixelBuffer tile = complexPage->renderTile({x, y, tw, th}, testScale, testDpr);
            if (!tile.isValid()) {
                std::cerr << "[FAIL] Failed rendering shifted tile at (" << x << ", " << y << ")" << std::endl;
                return 1;
            }
            for (int r = 0; r < th; ++r) {
                const uint8_t* srcRow = tile.data() + r * tile.stride();
                uint8_t* dstRow = shiftedStitchedBuf.data() + (y + r) * shiftedStitchedBuf.stride() + x * 4;
                std::memcpy(dstRow, srcRow, tw * 4);
            }
            x += tw;
        }
        y += th;
    }

    int shiftedDiffBytes = 0;
    int shiftedMaxDiff = 0;
    for (int y = 0; y < fullH; ++y) {
        const uint8_t* fullRow = fullPageBuf.data() + y * fullPageBuf.stride();
        const uint8_t* stitchRow = shiftedStitchedBuf.data() + y * shiftedStitchedBuf.stride();
        for (int b = 0; b < fullW * 4; ++b) {
            int d = std::abs(static_cast<int>(fullRow[b]) - static_cast<int>(stitchRow[b]));
            if (d > 0) {
                ++shiftedDiffBytes;
                if (d > shiftedMaxDiff) shiftedMaxDiff = d;
            }
        }
    }
    std::cout << "  [SHIFTED GRID DIAGNOSTIC]\n"
              << "     Total differing bytes: " << shiftedDiffBytes << ", Max delta: " << shiftedMaxDiff << " / 255" << std::endl;

    int maxObserved = std::max(maxDiff, shiftedMaxDiff);
    if (maxObserved > 3) {
        std::cerr << "[FAIL] Delta exceeded 3/255: " << maxObserved << std::endl;
        return 1;
    }
    std::cout << "  -> Passed: Raster difference bounded at " << maxObserved << "/255 across both grids." << std::endl;

    // Test 13: Sub-Pixel Fractional Edge Straddling and Partial Blend Verification (X and Y axes)
    std::cout << "[TEST 13] Testing Sub-Pixel Fractional Edge Straddling and Partial Blend at Extreme Zoom..." << std::endl;
    std::string subpixelFixturePath = "subpixel_test.pdf";
    generateSubpixelPdfFixture(subpixelFixturePath);

    auto subpixelDoc = pdf::createDocument();
    if (subpixelDoc->loadFromFile(subpixelFixturePath) != pdf::DocumentError::None) {
        std::cerr << "[FAIL] Failed to load subpixel fixture PDF" << std::endl;
        return 1;
    }
    auto subpixelPage = subpixelDoc->getPage(0);
    if (!subpixelPage) {
        std::cerr << "[FAIL] Failed to acquire page from subpixel fixture" << std::endl;
        return 1;
    }

    constexpr double EXTREME_ZOOM = 15.0;
    constexpr double EXTREME_DPR = 2.0; // Total 30.0x scale
    int extremeW = 0, extremeH = 0;
    subpixelPage->getPixelDimensions(EXTREME_ZOOM, EXTREME_DPR, extremeW, extremeH);

    // Target box has fractional left edge: x = 20.35 pt -> at 30x scale: 610.5 px.
    // Distance from top edge: 842 - 812.351 = 29.649 pt -> at 30x scale: 889.47 px.
    // Left edge straddle:
    // Pixel 609 is outside (white background).
    // Pixel 610 is the fractional boundary pixel (anti-aliased blend).
    // Pixel 611 is inside the blue rectangle.
    int anchorX = 610;
    int targetTop = 890;

    // 13a. Left Edge Horizontal Straddle Tile: [anchorX - 50, targetTop + 10, width=100, height=20]
    pdf::PixelBuffer leftTile = subpixelPage->renderTile({anchorX - 50, targetTop + 10, 100, 20}, EXTREME_ZOOM, EXTREME_DPR);
    if (!leftTile.isValid() || leftTile.width() != 100 || leftTile.height() != 20) {
        std::cerr << "[FAIL] Failed to render left fractional edge straddle tile" << std::endl;
        return 1;
    }

    const uint32_t* leftRow10 = reinterpret_cast<const uint32_t*>(leftTile.data() + 10 * leftTile.stride());
    uint8_t leftR49 = static_cast<uint8_t>((leftRow10[49] >> 16) & 0xFF);
    uint8_t leftR50 = static_cast<uint8_t>((leftRow10[50] >> 16) & 0xFF);
    uint8_t leftR51 = static_cast<uint8_t>((leftRow10[51] >> 16) & 0xFF);

    if (leftR49 < 240 || leftR50 < 100 || leftR50 > 160 || leftR51 > 15) {
        std::cout << "  [DEBUG] Left straddle column values:\n"
                  << "     Col 49 (outside): R=" << static_cast<int>(leftR49) << "\n"
                  << "     Col 50 (blend)  : R=" << static_cast<int>(leftR50) << "\n"
                  << "     Col 51 (inside) : R=" << static_cast<int>(leftR51) << "\n";
        std::cerr << "[FAIL] Left edge sub-pixel partial blend failed expected range [100, 160] at col 50!" << std::endl;
        return 1;
    }
    std::cout << "  -> Left edge boundary verified at exact col 50: Outside R=" << static_cast<int>(leftR49) 
              << " -> Blend R=" << static_cast<int>(leftR50) 
              << " -> Inside R=" << static_cast<int>(leftR51) << std::endl;

    // 13b. Top Edge Vertical Straddle Tile: [anchorX + 10, anchorY - 50, width=20, height=100]
    // The top edge is at y = 889.5 px.
    // Tile y extends from anchorY - 50 = 839 to 939.
    // Row 49 is at y = 888 (outside, white).
    // Row 50 is at y = 889 (fractional boundary pixel).
    // Row 51 is at y = 890 (inside, blue).
    int anchorY = 889;
    pdf::PixelBuffer topTile = subpixelPage->renderTile({anchorX + 10, anchorY - 50, 20, 100}, EXTREME_ZOOM, EXTREME_DPR);
    if (!topTile.isValid() || topTile.width() != 20 || topTile.height() != 100) {
        std::cerr << "[FAIL] Failed to render top fractional edge straddle tile" << std::endl;
        return 1;
    }

    uint8_t topR49 = static_cast<uint8_t>((reinterpret_cast<const uint32_t*>(topTile.data() + 49 * topTile.stride())[10] >> 16) & 0xFF);
    uint8_t topR50 = static_cast<uint8_t>((reinterpret_cast<const uint32_t*>(topTile.data() + 50 * topTile.stride())[10] >> 16) & 0xFF);
    uint8_t topR51 = static_cast<uint8_t>((reinterpret_cast<const uint32_t*>(topTile.data() + 51 * topTile.stride())[10] >> 16) & 0xFF);

    if (topR49 < 240 || topR50 < 100 || topR50 > 160 || topR51 > 15) {
        std::cout << "  [DEBUG] Top straddle row values (Col 10):\n"
                  << "     Row 49 (outside): R=" << static_cast<int>(topR49) << "\n"
                  << "     Row 50 (blend)  : R=" << static_cast<int>(topR50) << "\n"
                  << "     Row 51 (inside) : R=" << static_cast<int>(topR51) << "\n";
        std::cerr << "[FAIL] Top edge sub-pixel partial blend failed expected range [100, 160] at row 50!" << std::endl;
        return 1;
    }
    std::cout << "  -> Top edge boundary verified at exact row 50: Outside R=" << static_cast<int>(topR49) 
              << " -> Blend R=" << static_cast<int>(topR50) 
              << " -> Inside R=" << static_cast<int>(topR51) << std::endl;
    std::cout << "  -> Passed: Sub-pixel anti-aliased edge blends confirmed on both horizontal and vertical axes." << std::endl;

    // Test 14: Text extraction, character bounding boxes, hit-testing, and selection
    std::cout << "[TEST 14] Testing PageText extraction, character bounding boxes, hit-testing, and selection..." << std::endl;
    {
        std::string textFixturePath = "text_test.pdf";
        generateTextPdfFixture(textFixturePath, "Hello PDF World!");

        auto textDoc = pdf::createDocument();
        if (textDoc->loadFromFile(textFixturePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load text fixture PDF" << std::endl;
            return 1;
        }

        auto textPage = textDoc->getPage(0);
        if (!textPage) {
            std::cerr << "[FAIL] Failed to acquire page from text fixture" << std::endl;
            return 1;
        }

        pdf::PageText pt = textPage->extractText();
        if (pt.empty() || pt.charCount() != 16) {
            std::cerr << "[FAIL] Expected 16 characters extracted, got " << pt.charCount() << std::endl;
            return 1;
        }

        // Verify bounding boxes: top-down page coordinates (left, top, right, bottom)
        for (size_t i = 0; i < pt.charCount(); ++i) {
            const auto& box = pt.chars[i];
            if (!box.isValid()) {
                std::cerr << "[FAIL] Invalid character bounding box at index " << i << std::endl;
                return 1;
            }
            if (box.left < 0.0 || box.right > 595.0 || box.top < 0.0 || box.bottom > 842.0) {
                std::cerr << "[FAIL] Character box outside page boundaries at index " << i << std::endl;
                return 1;
            }
        }

        // Substring extraction
        std::u16string helloU16 = pt.getSelectedText(0, 4);
        if (helloU16 != u"Hello") {
            std::cerr << "[FAIL] Expected 'Hello' for indices [0..4], got unexpected text" << std::endl;
            return 1;
        }

        std::u16string fullU16 = pt.getSelectedText(0, 15);
        if (fullU16 != u"Hello PDF World!") {
            std::cerr << "[FAIL] Expected 'Hello PDF World!' for indices [0..15], got unexpected text" << std::endl;
            return 1;
        }

        // Selection rectangles
        auto selRects = pt.getSelectionRects(0, 4);
        if (selRects.empty()) {
            std::cerr << "[FAIL] getSelectionRects returned empty for valid range [0..4]" << std::endl;
            return 1;
        }
        for (const auto& r : selRects) {
            if (!r.isValid() || r.width() <= 0.0 || r.height() <= 0.0) {
                std::cerr << "[FAIL] Selection rectangle has non-positive area" << std::endl;
                return 1;
            }
        }

        // Hit testing
        const auto& firstChar = pt.chars[0];
        double midX = (firstChar.left + firstChar.right) * 0.5;
        double midY = (firstChar.top + firstChar.bottom) * 0.5;
        int hit = pt.hitTest(midX, midY);
        if (hit != 0) {
            std::cerr << "[FAIL] hitTest at character center expected 0, got " << hit << std::endl;
            return 1;
        }

        int hitMiss = pt.hitTest(10.0, 10.0);
        if (hitMiss != -1) {
            std::cerr << "[FAIL] hitTest at empty margin expected -1, got " << hitMiss << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: 16 characters extracted, valid top-down boxes, hit-test and selection accurate." << std::endl;
    }

    // Test 15: Supplementary Unicode surrogate pair extraction and selection indexing
    std::cout << "[TEST 15] Testing Supplementary Unicode code points (>0xFFFF) and surrogate pairs..." << std::endl;
    {
        pdf::PageText suppPt;
        suppPt.pageIndex = 0;
        suppPt.widthPoints = 200.0;
        suppPt.heightPoints = 100.0;

        // Character 0: 'A' (U+0041)
        pdf::PageCharBox b0{10.0, 10.0, 20.0, 30.0, U'A'};
        // Character 1: ً‌„‍ Musical Symbol G Clef (U+1D11E)
        pdf::PageCharBox b1{25.0, 10.0, 45.0, 30.0, 0x1D11E};
        // Character 2: 'B' (U+0042)
        pdf::PageCharBox b2{50.0, 10.0, 60.0, 30.0, U'B'};
        // Character 3: ًںڑ€ Rocket (U+1F680)
        pdf::PageCharBox b3{65.0, 10.0, 85.0, 30.0, 0x1F680};
        // Character 4: 'C' (U+0043)
        pdf::PageCharBox b4{90.0, 10.0, 100.0, 30.0, U'C'};

        suppPt.chars = {b0, b1, b2, b3, b4};

        // 1. Single character selections
        // Char 0: 'A'
        std::u16string sel0 = suppPt.getSelectedText(0, 0);
        if (sel0 != u"A") {
            std::cerr << "[FAIL] Expected 'A' at index 0" << std::endl;
            return 1;
        }

        // Char 1: U+1D11E -> UTF-16 surrogate pair D834 DD1E
        std::u16string sel1 = suppPt.getSelectedText(1, 1);
        if (sel1.size() != 2 || sel1[0] != 0xD834 || sel1[1] != 0xDD1E) {
            std::cerr << "[FAIL] Expected surrogate pair for U+1D11E at index 1" << std::endl;
            return 1;
        }

        // Char 2: 'B' -> MUST NOT BE MISALIGNED by the preceding surrogate pair!
        std::u16string sel2 = suppPt.getSelectedText(2, 2);
        if (sel2 != u"B") {
            std::cerr << "[FAIL] Expected 'B' at index 2 (misaligned by surrogate pair?)" << std::endl;
            return 1;
        }

        // Char 3: U+1F680 -> UTF-16 surrogate pair D83D DE80
        std::u16string sel3 = suppPt.getSelectedText(3, 3);
        if (sel3.size() != 2 || sel3[0] != 0xD83D || sel3[1] != 0xDE80) {
            std::cerr << "[FAIL] Expected surrogate pair for U+1F680 at index 3" << std::endl;
            return 1;
        }

        // Char 4: 'C' -> MUST NOT BE MISALIGNED!
        std::u16string sel4 = suppPt.getSelectedText(4, 4);
        if (sel4 != u"C") {
            std::cerr << "[FAIL] Expected 'C' at index 4" << std::endl;
            return 1;
        }

        // 2. Multi-character sub-range spanning surrogate pairs: [0..2] -> "A" + ً‌„‍ + "B"
        std::u16string selSpan = suppPt.getSelectedText(0, 2);
        if (selSpan.size() != 4 || selSpan[0] != u'A' || selSpan[1] != 0xD834 || selSpan[2] != 0xDD1E || selSpan[3] != u'B') {
            std::cerr << "[FAIL] Span [0..2] mismatch across surrogate pair" << std::endl;
            return 1;
        }

        // Full range [0..4]
        std::u16string fullSpan = suppPt.getSelectedText(0, 4);
        if (fullSpan.size() != 7) {
            std::cerr << "[FAIL] Full span length expected 7 UTF-16 code units, got " << fullSpan.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Synthetic Supplementary Unicode code points produce exact surrogate pairs without index drift." << std::endl;

        // 3. Extraction from an actual PDF document through PDFium
        std::string suppPdfPath = "actual_supp_unicode.pdf";
        generateSupplementaryUnicodePdfFixture(suppPdfPath);

        auto suppDoc = pdf::createDocument();
        if (suppDoc->loadFromFile(suppPdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load actual supplementary Unicode PDF" << std::endl;
            return 1;
        }

        auto suppPage = suppDoc->getPage(0);
        if (!suppPage) {
            std::cerr << "[FAIL] Failed to open page from actual supplementary Unicode PDF" << std::endl;
            return 1;
        }

        pdf::PageText extractedPt = suppPage->extractText();
        std::cout << "  [DEBUG] Extracted charCount=" << extractedPt.charCount() << std::endl;
        for (size_t i = 0; i < extractedPt.charCount(); ++i) {
            std::cout << "     char[" << i << "]: unicode=0x" << std::hex << static_cast<uint32_t>(extractedPt.chars[i].unicode)
                      << " box=[" << extractedPt.chars[i].left << ", " << extractedPt.chars[i].top
                      << ", " << extractedPt.chars[i].right << ", " << extractedPt.chars[i].bottom << "]"
                      << std::dec << std::endl;
        }

        // Validate characters decoded by PDFium from ToUnicode CMap
        if (extractedPt.chars[0].unicode != U'A') {
            std::cerr << "[FAIL] PDFium char 0 expected 'A', got U+" << std::hex << static_cast<uint32_t>(extractedPt.chars[0].unicode) << std::dec << std::endl;
            return 1;
        }
        if (extractedPt.chars[1].unicode != 0x1F600) {
            std::cerr << "[FAIL] PDFium char 1 expected U+1F600, got U+" << std::hex << static_cast<uint32_t>(extractedPt.chars[1].unicode) << std::dec << std::endl;
            return 1;
        }
        if (extractedPt.chars[2].unicode != U'B') {
            std::cerr << "[FAIL] PDFium char 2 expected 'B', got U+" << std::hex << static_cast<uint32_t>(extractedPt.chars[2].unicode) << std::dec << std::endl;
            return 1;
        }
        if (extractedPt.chars[3].unicode != 0x1F680) {
            std::cerr << "[FAIL] PDFium char 3 expected U+1F680, got U+" << std::hex << static_cast<uint32_t>(extractedPt.chars[3].unicode) << std::dec << std::endl;
            return 1;
        }
        if (extractedPt.chars[4].unicode != U'C') {
            std::cerr << "[FAIL] PDFium char 4 expected 'C', got U+" << std::hex << static_cast<uint32_t>(extractedPt.chars[4].unicode) << std::dec << std::endl;
            return 1;
        }

        // Substring extraction on real PDFium-extracted data
        std::u16string extSel0 = extractedPt.getSelectedText(0, 0);
        if (extSel0 != u"A") {
            std::cerr << "[FAIL] PDFium extracted getSelectedText(0, 0) mismatch" << std::endl;
            return 1;
        }
        std::u16string extSel1 = extractedPt.getSelectedText(1, 1);
        if (extSel1.size() != 2 || extSel1[0] != 0xD83D || extSel1[1] != 0xDE00) {
            std::cerr << "[FAIL] PDFium extracted getSelectedText(1, 1) surrogate mismatch" << std::endl;
            return 1;
        }
        std::u16string extSel2 = extractedPt.getSelectedText(2, 2);
        if (extSel2 != u"B") {
            std::cerr << "[FAIL] PDFium extracted getSelectedText(2, 2) misaligned by preceding surrogate pair" << std::endl;
            return 1;
        }
        std::u16string extSelFull = extractedPt.getSelectedText(0, 4);
        if (extSelFull.size() != 7) {
            std::cerr << "[FAIL] PDFium extracted full span expected 7 UTF-16 code units, got " << extSelFull.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Actual PDF parsed by PDFium extracted 5 characters with supplementary code points U+1F600 and U+1F680." << std::endl;
    }

    // Test 16: Text fallback reconstruction across merged surrogate pairs in production PdfiumPage
    std::cout << "[TEST 16] Testing fallback text reconstruction across merged surrogate pairs in PdfiumPage..." << std::endl;
    {
        std::string suppPdfPath = "actual_supp_unicode.pdf";
        auto suppDoc = pdf::createDocument();
        if (suppDoc->loadFromFile(suppPdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load actual supplementary Unicode PDF for fallback test" << std::endl;
            return 1;
        }

        auto suppPage = suppDoc->getPage(0);
        if (!suppPage) {
            std::cerr << "[FAIL] Failed to open page for fallback test" << std::endl;
            return 1;
        }

        // Enable hook to simulate FPDFText_GetText failure, forcing production extractText() to execute its fallback path
        pdf::PdfiumPage::setSimulateGetTextFailureForTesting(true);
        pdf::PageText pt = suppPage->extractText();
        pdf::PdfiumPage::setSimulateGetTextFailureForTesting(false);

        if (pt.empty() || pt.charCount() != 5) {
            std::cerr << "[FAIL] Fallback production extraction charCount mismatch: expected 5, got " << pt.charCount() << std::endl;
            return 1;
        }

        if (pt.text.size() != 7) {
            std::cerr << "[FAIL] Fallback reconstructed text size mismatch: expected 7 UTF-16 code units, got " << pt.text.size() << std::endl;
            return 1;
        }

        if (pt.getSelectedText(0, 4) != u"A\U0001F600B\U0001F680C") {
            std::cerr << "[FAIL] Fallback getSelectedText(0, 4) mismatch" << std::endl;
            return 1;
        }
        if (pt.getSelectedText(2, 2) != u"B") {
            std::cerr << "[FAIL] Fallback getSelectedText(2, 2) misaligned" << std::endl;
            return 1;
        }
        if (pt.getSelectedText(1, 1).size() != 2 || pt.getSelectedText(1, 1)[0] != 0xD83D || pt.getSelectedText(1, 1)[1] != 0xDE00) {
            std::cerr << "[FAIL] Fallback getSelectedText(1, 1) surrogate mismatch" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Production PdfiumPage::extractText() fallback correctly reconstructed supplementary text without OOB read." << std::endl;
    }

    // Test 17: Persian RTL text extraction, bidirectional highlight box merging, and background search
    std::cout << "[TEST 17] Testing Persian RTL text extraction, highlight merging, and text search..." << std::endl;
    {
        std::string persianPath = "persian_test.pdf";
        generatePersianPdfFixture(persianPath);

        auto persianDoc = pdf::createDocument();
        if (persianDoc->loadFromFile(persianPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load Persian PDF fixture" << std::endl;
            return 1;
        }

        auto persianPage = persianDoc->getPage(0);
        if (!persianPage) {
            std::cerr << "[FAIL] Failed to open page from Persian PDF fixture" << std::endl;
            return 1;
        }

        pdf::PageText pt = persianPage->extractText();
        std::cout << "  [DEBUG] Persian extracted charCount=" << pt.charCount() << std::endl;
        for (size_t i = 0; i < pt.charCount(); ++i) {
            std::cout << "     persian[" << i << "]: unicode=0x" << std::hex << static_cast<uint32_t>(pt.chars[i].unicode)
                      << " box=[" << pt.chars[i].left << ", " << pt.chars[i].top
                      << ", " << pt.chars[i].right << ", " << pt.chars[i].bottom << "]"
                      << std::dec << std::endl;
        }
        if (pt.charCount() != 9) {
            std::cerr << "[FAIL] Expected 9 characters in Persian text, got " << pt.charCount() << std::endl;
            return 1;
        }

        // Verify Arabic/Persian Unicode characters in logical reading order:
        // 'salam' (Seen 0x0633, Lam 0x0644, Alef 0x0627, Meem 0x0645)
        if (pt.chars[0].unicode != 0x0633 || pt.chars[1].unicode != 0x0644 ||
            pt.chars[2].unicode != 0x0627 || pt.chars[3].unicode != 0x0645) {
            std::cerr << "[FAIL] Persian characters mismatch for 'salam': "
                      << "c0=0x" << std::hex << static_cast<uint32_t>(pt.chars[0].unicode)
                      << " c1=0x" << static_cast<uint32_t>(pt.chars[1].unicode)
                      << " c2=0x" << static_cast<uint32_t>(pt.chars[2].unicode)
                      << " c3=0x" << static_cast<uint32_t>(pt.chars[3].unicode) << std::dec << std::endl;
            return 1;
        }

        // Substring extraction
        std::u16string salamU16 = pt.getSelectedText(0, 3);
        if (salamU16 != u"\u0633\u0644\u0627\u0645") {
            std::cerr << "[FAIL] getSelectedText(0, 3) expected 'salam'" << std::endl;
            return 1;
        }

        std::u16string jahanU16 = pt.getSelectedText(5, 8);
        if (jahanU16 != u"\u062C\u0647\u0627\u0646") {
            std::cerr << "[FAIL] getSelectedText(5, 8) expected 'jahan'" << std::endl;
            return 1;
        }

        // Test highlight rectangle merging for RTL character sequences
        auto salamRects = pt.getSelectionRects(0, 3);
        if (salamRects.size() != 1) {
            std::cerr << "[FAIL] Expected contiguous RTL highlight for 'salam' to merge into 1 rect, got " << salamRects.size() << std::endl;
            return 1;
        }
        if (!salamRects[0].isValid() || salamRects[0].width() <= 0.0 || salamRects[0].height() <= 0.0) {
            std::cerr << "[FAIL] Merged RTL highlight rectangle has non-positive area" << std::endl;
            return 1;
        }

        // Test asynchronous RenderWorker search on Persian document
        pdf::RenderWorker worker;
        worker.openDocumentSync(101, persianPath);

        std::atomic<int> matchCount{0};
        std::vector<pdf::SearchMatch> deliveredMatches;
        std::atomic<bool> searchDone{false};

        QObject::connect(&worker, &pdf::RenderWorker::searchMatchesFound, [&](int64_t, int64_t, int, const std::vector<pdf::SearchMatch>& matches) {
            matchCount += static_cast<int>(matches.size());
            deliveredMatches.insert(deliveredMatches.end(), matches.begin(), matches.end());
        });
        QObject::connect(&worker, &pdf::RenderWorker::searchCompleted, [&](int64_t, int64_t, int, bool) {
            searchDone = true;
        });

        // 1. Search for "salam" (exact Persian word)
        worker.startSearch(101, 1, QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85"), false, 1);
        worker.waitForIdle();
        QCoreApplication::processEvents();

        if (matchCount.load() != 1 || deliveredMatches.size() != 1) {
            std::cerr << "[FAIL] Search for 'salam' expected 1 match, got " << matchCount.load() << std::endl;
            return 1;
        }
        if (deliveredMatches[0].charStartIndex != 0 || deliveredMatches[0].charCount != 4) {
            std::cerr << "[FAIL] Match indices for 'salam' incorrect" << std::endl;
            return 1;
        }
        if (deliveredMatches[0].rects.size() != 1) {
            std::cerr << "[FAIL] Expected 1 merged highlight rect in search match, got " << deliveredMatches[0].rects.size() << std::endl;
            return 1;
        }

        // 2. Search for "jahan"
        matchCount = 0;
        deliveredMatches.clear();
        worker.startSearch(101, 2, QString::fromUtf8("\xd8\xac\xd9\x87\xd8\xa7\xd9\x86"), false, 1);
        worker.waitForIdle();
        QCoreApplication::processEvents();

        if (matchCount.load() != 1 || deliveredMatches.size() != 1) {
            std::cerr << "[FAIL] Search for 'jahan' expected 1 match, got " << matchCount.load() << std::endl;
            return 1;
        }
        if (deliveredMatches[0].charStartIndex != 5 || deliveredMatches[0].charCount != 4) {
            std::cerr << "[FAIL] Match indices for 'jahan' incorrect" << std::endl;
            return 1;
        }

        // 3. Case-insensitive Latin search test on text_test.pdf
        std::string latinPath = "text_test.pdf";
        generateTextPdfFixture(latinPath, "Hello PDF World!");
        worker.openDocumentSync(102, latinPath);

        worker.setRenderDelayForTesting(std::chrono::milliseconds(500));
        pdf::TileRenderRequest inFlightTile;
        inFlightTile.documentId = 102;
        inFlightTile.pageIndex = 0;
        inFlightTile.rect = pdf::PixelRect{0, 0, 64, 64};
        inFlightTile.scale = 1.0;
        inFlightTile.dpr = 1.0;
        inFlightTile.key = pdf::TileKey::create(102, 0, 0, 0, 1.0, 1.0);
        worker.enqueueRequest(inFlightTile);

        const auto tileDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (worker.progressSnapshot().second != static_cast<uint32_t>(pdf::ipc::WorkerOp::Tile) &&
               std::chrono::steady_clock::now() < tileDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (worker.progressSnapshot().second != static_cast<uint32_t>(pdf::ipc::WorkerOp::Tile)) {
            std::cerr << "[FAIL] Worker did not enter the tile operation for cancellation watchdog test." << std::endl;
            return 1;
        }
        worker.cancelSearch();
        if (worker.progressSnapshot().second != static_cast<uint32_t>(pdf::ipc::WorkerOp::Tile)) {
            std::cerr << "[FAIL] Cancelling search overwrote the in-flight tile operation status." << std::endl;
            return 1;
        }
        worker.waitForIdle();
        worker.setRenderDelayForTesting(std::chrono::milliseconds(0));

        matchCount = 0;
        deliveredMatches.clear();
        // Case-insensitive search
        worker.startSearch(102, 3, QStringLiteral("hello"), false, 1);
        worker.waitForIdle();
        QCoreApplication::processEvents();
        int caseInsensitiveMatches = matchCount.load();

        matchCount = 0;
        deliveredMatches.clear();
        // Case-sensitive search with mismatched casing
        worker.startSearch(102, 4, QStringLiteral("hElLo"), true, 1);
        worker.waitForIdle();
        QCoreApplication::processEvents();
        int caseSensitiveMatches = matchCount.load();

        if (caseInsensitiveMatches <= 0) {
            std::cerr << "[FAIL] Case-insensitive search expected matches for 'hello', got 0" << std::endl;
            return 1;
        }
        if (caseSensitiveMatches != 0) {
            std::cerr << "[FAIL] Case-sensitive search for 'hElLo' expected 0 matches, got " << caseSensitiveMatches << std::endl;
            return 1;
        }

        // 4. Cancel search test: starting a search and immediately canceling
        worker.startSearch(102, 5, QStringLiteral("a"), false, 1);
        worker.cancelSearch();
        worker.waitForIdle();

        // 5. waitForIdle() must also cover a search page that the engine thread has already picked
        //    up but not finished. The page is accounted for (nextPageToSearch) when it is picked, so
        //    without a "search running" flag the worker looked idle while the page's text extraction
        //    and match delivery were still in flight, and callers read zero matches (seen as an
        //    intermittent failure of this suite under CPU contention).
        for (int i = 0; i < 400; ++i) {
            matchCount = 0;
            deliveredMatches.clear();
            worker.startSearch(102, 1000 + i, QStringLiteral("hello"), false, 1);
            worker.waitForIdle();
            QCoreApplication::processEvents();
            if (matchCount.load() <= 0) {
                std::cerr << "[FAIL] waitForIdle() returned while a search page was still in flight (iteration " << i
                          << ", 0 matches)." << std::endl;
                return 1;
            }
        }

        std::cout << "[TEST 18] Testing Persian/Arabic normalization, whitespace folding, and bounded results..." << std::endl;
        pdf::PageText normalizedPage;
        normalizedPage.pageIndex = 4;
        const std::u32string normalizedSource = U"ك ي می\u200cخواهم\n۱۲۳";
        for (size_t i = 0; i < normalizedSource.size(); ++i) {
            const double left = static_cast<double>(i * 10);
            normalizedPage.chars.push_back({left, 0.0, left + 8.0, 12.0, normalizedSource[i]});
        }
        bool normalizedTruncated = false;
        const auto normalizedMatches = pdf::findTextInPage(
            normalizedPage, QString::fromUtf8("ک ی میخواهم 123"), false, 10, &normalizedTruncated);
        if (normalizedMatches.size() != 1 || normalizedTruncated ||
            normalizedMatches[0].charStartIndex != 0 ||
            normalizedMatches[0].charCount != static_cast<int>(normalizedSource.size())) {
            std::cerr << "[FAIL] Persian/Arabic variants, ZWNJ, line break, and digit normalization did not match." << std::endl;
            return 1;
        }
        for (auto& ch : normalizedPage.chars) {
            if (ch.unicode >= 0x06F0 && ch.unicode <= 0x06F9) {
                ch.unicode = 0x0660 + (ch.unicode - 0x06F0);
            }
        }
        const auto arabicDigitMatches = pdf::findTextInPage(
            normalizedPage, QString::fromUtf8("ک ی میخواهم 123"), false, 10);
        if (arabicDigitMatches.size() != 1) {
            std::cerr << "[FAIL] Arabic-Indic digits were not normalized to ASCII digits." << std::endl;
            return 1;
        }

        pdf::PageText orthographicPage;
        orthographicPage.pageIndex = 6;
        const std::u32string orthographicSource = U"آموزش أَ إِ ٱ ة ۀ ڪ ى ي";
        for (size_t i = 0; i < orthographicSource.size(); ++i) {
            const double left = static_cast<double>(i * 10);
            orthographicPage.chars.push_back({left, 0.0, left + 8.0, 12.0, orthographicSource[i]});
        }
        const std::u32string orthographicQuery = U"اموزش ا ا ا ه ه ک ی ی";
        const QString orthographicQueryString = QString::fromUcs4(
            orthographicQuery.data(), static_cast<qsizetype>(orthographicQuery.size()));
        const auto orthographicMatches = pdf::findTextInPage(
            orthographicPage, orthographicQueryString, false, 10);
        if (orthographicMatches.size() != 1) {
            std::cerr << "[FAIL] Alef, teh marbuta, harakat, swash kaf, or yeh variants failed normalization." << std::endl;
            return 1;
        }

        pdf::PageText repeatedPage;
        repeatedPage.pageIndex = 5;
        repeatedPage.chars.reserve(static_cast<size_t>(pdf::MAX_SEARCH_MATCHES + 2));
        for (int i = 0; i < pdf::MAX_SEARCH_MATCHES + 2; ++i) {
            const double left = static_cast<double>(i);
            repeatedPage.chars.push_back({left, 0.0, left + 0.8, 12.0, U'a'});
        }
        bool capped = false;
        const auto cappedMatches = pdf::findTextInPage(repeatedPage, QStringLiteral("a"), false, 3, &capped);
        if (cappedMatches.size() != 3 || !capped ||
            cappedMatches[0].charStartIndex != 0 || cappedMatches[2].charStartIndex != 2) {
            std::cerr << "[FAIL] Search match limit did not return exactly the configured cap and mark truncation." << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Persian text extracted with accurate code points, RTL highlight boxes merged, and case-sensitive/case-insensitive search verified." << std::endl;
    }

    // Test 18: Document Outline / Bookmarks extraction
    std::cout << "[TEST 18] Testing Document Outline / Bookmarks hierarchical extraction..." << std::endl;
    {
        QTemporaryDir outlineTempDir;
        if (!outlineTempDir.isValid()) {
            std::cerr << "[FAIL] Test 18: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string outlinePdf = outlineTempDir.filePath(QStringLiteral("render_test_outline.pdf")).toStdString();
        generateOutlinePdfFixture(outlinePdf);

        auto doc = pdf::createDocument();
        auto err = doc->loadFromFile(outlinePdf);
        if (err != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open outline PDF fixture: " << static_cast<int>(err) << std::endl;
            return 1;
        }

        auto outline = doc->getOutline();
        if (outline.size() != 3) {
            std::cerr << "[FAIL] Expected 3 top-level outline items, got " << outline.size() << std::endl;
            return 1;
        }

        // Check Chapter 1
        if (outline[0].title != "Chapter 1") {
            std::cerr << "[FAIL] Expected title 'Chapter 1', got: " << outline[0].title.toStdString() << std::endl;
            return 1;
        }
        if (outline[0].pageIndex != 0) {
            std::cerr << "[FAIL] Expected pageIndex 0 for Chapter 1, got: " << outline[0].pageIndex << std::endl;
            return 1;
        }
        if (outline[0].children.size() != 1) {
            std::cerr << "[FAIL] Expected 1 child under Chapter 1, got: " << outline[0].children.size() << std::endl;
            return 1;
        }

        // Check Section 1.1
        if (outline[0].children[0].title != "Section 1.1") {
            std::cerr << "[FAIL] Expected child title 'Section 1.1', got: " << outline[0].children[0].title.toStdString() << std::endl;
            return 1;
        }
        if (outline[0].children[0].pageIndex != 0) {
            std::cerr << "[FAIL] Expected pageIndex 0 for Section 1.1, got: " << outline[0].children[0].pageIndex << std::endl;
            return 1;
        }

        // Check Chapter 2
        if (outline[1].title != "Chapter 2") {
            std::cerr << "[FAIL] Expected title 'Chapter 2', got: " << outline[1].title.toStdString() << std::endl;
            return 1;
        }
        if (outline[1].pageIndex != 2) {
            std::cerr << "[FAIL] Expected pageIndex 2 for Chapter 2, got: " << outline[1].pageIndex << std::endl;
            return 1;
        }
        if (!outline[1].hasTargetY || std::abs(outline[1].targetYFraction - 0.12) > 0.01) {
            std::cerr << "[FAIL] Rotated CropBox destination did not map to displayed page coordinates: "
                      << outline[1].targetYFraction << std::endl;
            return 1;
        }

        if (outline[2].title != "Preface" || outline[2].pageIndex != -1) {
            std::cerr << "[FAIL] Bookmark without a destination was not represented correctly." << std::endl;
            return 1;
        }

        const std::string cyclicOutlinePdf = outlineTempDir.filePath(QStringLiteral("render_test_cyclic_outline.pdf")).toStdString();
        generateOutlinePdfFixture(cyclicOutlinePdf, true);
        auto cyclicDoc = pdf::createDocument();
        if (cyclicDoc->loadFromFile(cyclicOutlinePdf) != pdf::DocumentError::None ||
            cyclicDoc->getOutline().size() != 3) {
            std::cerr << "[FAIL] Cyclic outline links were not bounded during extraction." << std::endl;
            return 1;
        }
        const std::string cyclicChildPdf = outlineTempDir.filePath(QStringLiteral("render_test_cyclic_child_outline.pdf")).toStdString();
        generateOutlinePdfFixture(cyclicChildPdf, false, true);
        auto cyclicChildDoc = pdf::createDocument();
        if (cyclicChildDoc->loadFromFile(cyclicChildPdf) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Could not open cyclic child-to-parent outline fixture." << std::endl;
            return 1;
        }
        const auto cyclicChildOutline = cyclicChildDoc->getOutline();
        if (cyclicChildOutline.size() != 3 || cyclicChildOutline[0].children.size() != 1) {
            std::cerr << "[FAIL] Child-to-parent bookmark cycle was not bounded during extraction." << std::endl;
            return 1;
        }

        // Test document with no outline returns empty vector
        const std::string noOutlinePdf = outlineTempDir.filePath(QStringLiteral("render_no_outline.pdf")).toStdString();
        generateMultiPageFixture(noOutlinePdf);
        auto noOutlineDoc = pdf::createDocument();
        noOutlineDoc->loadFromFile(noOutlinePdf);
        auto emptyOutline = noOutlineDoc->getOutline();
        if (!emptyOutline.empty()) {
            std::cerr << "[FAIL] Document without outline returned non-empty outline!" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Document Outline hierarchy, destination validity, and cyclic-link safety verified." << std::endl;
    }

    std::cout << "[TEST 19] Testing PDF page labels with and without /PageLabels dictionaries..." << std::endl;
    {
        QTemporaryDir labelsTempDir;
        if (!labelsTempDir.isValid()) {
            std::cerr << "[FAIL] Test 19: Failed to create temp dir" << std::endl;
            return 1;
        }
        // 1. Without /PageLabels dictionary: default 1-based decimal labels ("1", "2", "3", "4")
        const std::string noLabelsPdf = labelsTempDir.filePath(QStringLiteral("render_no_page_labels.pdf")).toStdString();
        generateMultiPageFixture(noLabelsPdf);
        auto docNoLabels = pdf::createDocument();
        if (docNoLabels->loadFromFile(noLabelsPdf) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document without page labels." << std::endl;
            return 1;
        }
        auto labelsNoDict = docNoLabels->getPageLabels();
        if (labelsNoDict.size() != 4) {
            std::cerr << "[FAIL] Expected 4 page labels, got: " << labelsNoDict.size() << std::endl;
            return 1;
        }
        for (int i = 0; i < 4; ++i) {
            std::string expected = std::to_string(i + 1);
            if (labelsNoDict[i] != expected) {
                std::cerr << "[FAIL] Default label mismatch for page " << i << ": expected " << expected << ", got " << labelsNoDict[i] << std::endl;
                return 1;
            }
        }

        // 2. With /PageLabels dictionary: Roman numerals ("i", "ii") and prefixed decimal ("A-1", "A-2")
        const std::string withLabelsPdf = labelsTempDir.filePath(QStringLiteral("render_with_page_labels.pdf")).toStdString();
        generatePageLabelsPdfFixture(withLabelsPdf);
        auto docWithLabels = pdf::createDocument();
        if (docWithLabels->loadFromFile(withLabelsPdf) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to open document with page labels." << std::endl;
            return 1;
        }
        auto labelsWithDict = docWithLabels->getPageLabels();
        if (labelsWithDict.size() != 4) {
            std::cerr << "[FAIL] Expected 4 page labels, got: " << labelsWithDict.size() << std::endl;
            return 1;
        }
        const std::vector<std::string> expectedWithDict = {"i", "ii", "A-1", "A-2"};
        for (size_t i = 0; i < expectedWithDict.size(); ++i) {
            if (labelsWithDict[i] != expectedWithDict[i]) {
                std::cerr << "[FAIL] Dictionary label mismatch for page " << i << ": expected " << expectedWithDict[i] << ", got " << labelsWithDict[i] << std::endl;
                return 1;
            }
        }

        std::cout << "  -> Passed: Page label extraction verified with and without /PageLabels dictionaries." << std::endl;
    }

    // Test 20: Rotated whole-page and tile rendering (0, 90, 180, 270 degrees)
    std::cout << "[TEST 20] Testing rotated whole-page, thumbnail, and tile rendering with asymmetric corner-color fixture..." << std::endl;
    {
        QTemporaryDir cornerTempDir;
        if (!cornerTempDir.isValid()) {
            std::cerr << "[FAIL] Test 20: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string cornerFixturePath = cornerTempDir.filePath(QStringLiteral("corner_color_test.pdf")).toStdString();
        generateCornerColorPdfFixture(cornerFixturePath);

        auto rotDoc = pdf::createDocument();
        if (rotDoc->loadFromFile(cornerFixturePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load corner_color_test.pdf for rotation test" << std::endl;
            return 1;
        }
        auto page = rotDoc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Failed to acquire page for rotation test" << std::endl;
            return 1;
        }

        auto getPixelColor = [](const pdf::PixelBuffer& buf, int x, int y) -> std::tuple<uint8_t, uint8_t, uint8_t> {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(buf.data() + y * buf.stride());
            uint32_t px = row[x];
            return {static_cast<uint8_t>((px >> 16) & 0xFF),
                    static_cast<uint8_t>((px >> 8) & 0xFF),
                    static_cast<uint8_t>(px & 0xFF)};
        };

        auto isRed = [](const std::tuple<uint8_t, uint8_t, uint8_t>& c) {
            return std::get<0>(c) > 200 && std::get<1>(c) < 50 && std::get<2>(c) < 50;
        };
        auto isGreen = [](const std::tuple<uint8_t, uint8_t, uint8_t>& c) {
            return std::get<0>(c) < 50 && std::get<1>(c) > 200 && std::get<2>(c) < 50;
        };
        auto isBlue = [](const std::tuple<uint8_t, uint8_t, uint8_t>& c) {
            return std::get<0>(c) < 50 && std::get<1>(c) < 50 && std::get<2>(c) > 200;
        };
        auto isYellow = [](const std::tuple<uint8_t, uint8_t, uint8_t>& c) {
            return std::get<0>(c) > 200 && std::get<1>(c) > 200 && std::get<2>(c) < 50;
        };

        // 1. Unrotated 0 deg: 400 x 600 px
        // TL=Red, TR=Green, BR=Blue, BL=Yellow
        pdf::PixelBuffer buf0 = page->renderWholePage(1.0, 1.0, 0);
        if (!buf0.isValid() || buf0.width() != 400 || buf0.height() != 600) {
            std::cerr << "[FAIL] 0 deg whole page dimensions incorrect: " << buf0.width() << "x" << buf0.height() << std::endl;
            return 1;
        }
        if (!isRed(getPixelColor(buf0, 50, 50)) ||
            !isGreen(getPixelColor(buf0, 350, 50)) ||
            !isBlue(getPixelColor(buf0, 350, 550)) ||
            !isYellow(getPixelColor(buf0, 50, 550))) {
            std::cerr << "[FAIL] 0 deg corner colors incorrect" << std::endl;
            return 1;
        }

        // 2. Rotated 90 deg: 600 x 400 px
        // TL=Yellow, TR=Red, BR=Green, BL=Blue
        pdf::PixelBuffer buf90 = page->renderWholePage(1.0, 1.0, 90);
        if (!buf90.isValid() || buf90.width() != 600 || buf90.height() != 400) {
            std::cerr << "[FAIL] 90 deg whole page dimensions incorrect: " << buf90.width() << "x" << buf90.height() << std::endl;
            return 1;
        }
        if (!isYellow(getPixelColor(buf90, 50, 50)) ||
            !isRed(getPixelColor(buf90, 550, 50)) ||
            !isGreen(getPixelColor(buf90, 550, 350)) ||
            !isBlue(getPixelColor(buf90, 50, 350))) {
            std::cerr << "[FAIL] 90 deg corner colors incorrect (orientation mismatch)" << std::endl;
            return 1;
        }

        // 3. Rotated 180 deg: 400 x 600 px
        // TL=Blue, TR=Yellow, BR=Red, BL=Green
        pdf::PixelBuffer buf180 = page->renderWholePage(1.0, 1.0, 180);
        if (!buf180.isValid() || buf180.width() != 400 || buf180.height() != 600) {
            std::cerr << "[FAIL] 180 deg whole page dimensions incorrect: " << buf180.width() << "x" << buf180.height() << std::endl;
            return 1;
        }
        if (!isBlue(getPixelColor(buf180, 50, 50)) ||
            !isYellow(getPixelColor(buf180, 350, 50)) ||
            !isRed(getPixelColor(buf180, 350, 550)) ||
            !isGreen(getPixelColor(buf180, 50, 550))) {
            std::cerr << "[FAIL] 180 deg corner colors incorrect (orientation mismatch)" << std::endl;
            return 1;
        }

        // 4. Rotated 270 deg: 600 x 400 px
        // TL=Green, TR=Blue, BR=Yellow, BL=Red
        pdf::PixelBuffer buf270 = page->renderWholePage(1.0, 1.0, 270);
        if (!buf270.isValid() || buf270.width() != 600 || buf270.height() != 400) {
            std::cerr << "[FAIL] 270 deg whole page dimensions incorrect: " << buf270.width() << "x" << buf270.height() << std::endl;
            return 1;
        }
        if (!isGreen(getPixelColor(buf270, 50, 50)) ||
            !isBlue(getPixelColor(buf270, 550, 50)) ||
            !isYellow(getPixelColor(buf270, 550, 350)) ||
            !isRed(getPixelColor(buf270, 50, 350))) {
            std::cerr << "[FAIL] 270 deg corner colors incorrect (orientation mismatch)" << std::endl;
            return 1;
        }

        // 5. Stitched tile equality at 90 deg (2x2 grid, each tile 300 x 200 px)
        pdf::PixelBuffer stitched90 = pdf::PixelBuffer::allocate(600, 400, pdf::PixelFormat::BGRX8888);
        for (int ty = 0; ty < 2; ++ty) {
            for (int tx = 0; tx < 2; ++tx) {
                int x = tx * 300;
                int y = ty * 200;
                pdf::PixelBuffer tile = page->renderTile({x, y, 300, 200}, 1.0, 1.0, 90);
                if (!tile.isValid() || tile.width() != 300 || tile.height() != 200) {
                    std::cerr << "[FAIL] 90 deg tile render failed at (" << x << ", " << y << ")" << std::endl;
                    return 1;
                }
                for (int r = 0; r < 200; ++r) {
                    const uint8_t* srcRow = tile.data() + r * tile.stride();
                    uint8_t* dstRow = stitched90.data() + (y + r) * stitched90.stride() + x * 4;
                    std::memcpy(dstRow, srcRow, 300 * 4);
                }
            }
        }

        // Compare stitched90 against buf90 byte-by-byte
        int diffCount = 0;
        for (int y = 0; y < 400; ++y) {
            const uint8_t* rowA = buf90.data() + y * buf90.stride();
            const uint8_t* rowB = stitched90.data() + y * stitched90.stride();
            if (std::memcmp(rowA, rowB, 600 * 4) != 0) {
                ++diffCount;
            }
        }
        if (diffCount > 0) {
            std::cerr << "[FAIL] Stitched 90 deg tiles do not match whole page 90 deg render! Mismatched rows: " << diffCount << std::endl;
            return 1;
        }

        // 6. Thumbnail rotated rendering check at 90 deg
        pdf::PixelBuffer thumb90 = page->renderThumbnail(150, 90);
        if (!thumb90.isValid() || thumb90.width() != 150) {
            std::cerr << "[FAIL] Rotated 90 deg thumbnail failed or wrong width: " << thumb90.width() << std::endl;
            return 1;
        }
        // At 90 deg (600x400 aspect ratio 3:2), targetWidth=150 should produce targetHeight=100
        if (thumb90.height() != 100) {
            std::cerr << "[FAIL] Rotated 90 deg thumbnail height incorrect: expected 100, got " << thumb90.height() << std::endl;
            return 1;
        }
        if (!isYellow(getPixelColor(thumb90, 15, 15)) || !isRed(getPixelColor(thumb90, 135, 15))) {
            std::cerr << "[FAIL] Rotated 90 deg thumbnail corner colors incorrect" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Asymmetric corner-colors verified across 0, 90, 180, 270 deg; 90 deg stitched tiles byte-equal to whole page; rotated thumbnail aspect and orientation verified." << std::endl;
    }

    // --- TEST 21: redaction source handling in the engine worker (sync open path + unpinned large files) ---
    std::cout << "[TEST 21] Testing redaction source pinning, sync-open registration and the large-file change guard..." << std::endl;
    {
        QTemporaryDir srcDir;
        if (!srcDir.isValid()) {
            std::cerr << "[FAIL] temp dir" << std::endl;
            return 1;
        }
        const QString copyPath = srcDir.path() + QStringLiteral("/doc.pdf");

        struct Outcome {
            std::mutex m;
            bool ready{false};
            bool failed{false};
            int pages{0};
            QString message;
        };
        auto redactOnce = [&](pdf::RenderWorker& w, int64_t docId, Outcome& out) {
            QObject::connect(&w, &pdf::RenderWorker::redactDocumentReady,
                [&out](int64_t, const pdf::ipc::RedactDocumentResponse& r) {
                    std::lock_guard<std::mutex> l(out.m);
                    out.ready = true;
                    out.pages = r.pageCount;
                });
            QObject::connect(&w, &pdf::RenderWorker::redactDocumentFailed,
                [&out](int64_t, const QString& msg) {
                    std::lock_guard<std::mutex> l(out.m);
                    out.failed = true;
                    out.message = msg;
                });
            std::vector<pdf::ipc::PageRedactionItem> items;
            pdf::ipc::PageRedactionItem it;
            it.pageIndex = 0;
            it.rects.push_back(pdf::ipc::RedactRect{50.0, 50.0, 200.0, 100.0});
            items.push_back(it);
            w.requestRedactDocument(docId, items, 150.0, 1);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    std::lock_guard<std::mutex> l(out.m);
                    if (out.ready || out.failed) break;
                }
                QCoreApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };

        // (a) A document opened through openDocumentSync (the in-process path) must be redactable and must
        //     redact THAT document. This path used to leave the previous document's source registered.
        {
            QFile::remove(copyPath);
            QFile::copy(QString::fromStdString(samplePath), copyPath);
            pdf::RenderWorker w;
            auto opened = w.openDocumentSync(21, copyPath.toStdString());
            if (opened.error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] sync open for redaction source test" << std::endl;
                return 1;
            }
            QFile::remove(copyPath); // pinned: the redaction must not need the file any more
            Outcome out;
            redactOnce(w, 21, out);
            if (!out.ready || out.pages != opened.pageCount) {
                std::cerr << "[FAIL] redaction after openDocumentSync did not use the opened bytes: " << out.message.toStdString() << std::endl;
                return 1;
            }
            w.closeDocumentSync();
        }

#ifdef PDF_WORKER_TEST_HOOKS
        // (b) Above the pin limit the file is opened by path; redaction must then refuse if it changed.
        {
            QFile::remove(copyPath);
            QFile::copy(QString::fromStdString(samplePath), copyPath);
            pdf::RenderWorker w;
            w.setMaxPinnedBytesForTesting(0); // force the unpinned (large-file) path
            auto opened = w.openDocumentSync(22, copyPath.toStdString());
            if (opened.error != pdf::DocumentError::None) {
                std::cerr << "[FAIL] unpinned open for large-file guard test" << std::endl;
                return 1;
            }
            {
                // Unchanged file: still redactable.
                pdf::RenderWorker w2;
                w2.setMaxPinnedBytesForTesting(0);
                auto o2 = w2.openDocumentSync(23, copyPath.toStdString());
                Outcome okOut;
                if (o2.error != pdf::DocumentError::None) { std::cerr << "[FAIL] open w2" << std::endl; return 1; }
                redactOnce(w2, 23, okOut);
                if (!okOut.ready) {
                    std::cerr << "[FAIL] unpinned but unchanged file should be redactable: " << okOut.message.toStdString() << std::endl;
                    return 1;
                }
                w2.closeDocumentSync();
            }
            {
                QFile f(copyPath);
                if (f.open(QIODevice::Append)) f.write("\n% appended after open\n");
            }
            Outcome out;
            redactOnce(w, 22, out);
            if (!out.failed || !out.message.contains(QStringLiteral("changed on disk"))) {
                std::cerr << "[FAIL] redaction of a changed, unpinned file must be refused (ready=" << out.ready << ", msg='"
                          << out.message.toStdString() << "')" << std::endl;
                return 1;
            }
            w.closeDocumentSync();
        }
#endif
        std::cout << "  -> Passed: redaction reads the pinned/opened bytes; changed large files are refused." << std::endl;
    }

    // Test 21: AcroForm field values are drawn by the viewer's render path (whole page, tile, rotation)
    std::cout << "[TEST 22] Testing form field (widget) appearances are rendered..." << std::endl;
    {
        // Fixture lives next to sample.pdf's repository root: <root>/tests/fixtures/redaction/annots_forms.pdf
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        const std::string formPath = root + "/tests/fixtures/redaction/annots_forms.pdf";

        auto fdoc = pdf::createDocument();
        if (!fdoc || fdoc->loadFromFile(formPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Cannot open form fixture " << formPath << std::endl;
            return 1;
        }
        auto fpage = fdoc->getPage(0);
        if (!fpage) { std::cerr << "[FAIL] Form fixture has no page 0" << std::endl; return 1; }

        // Count dark pixels inside a rectangle of a BGRX buffer
        auto darkIn = [](const pdf::PixelBuffer& b, int x0, int y0, int x1, int y1) {
            int n = 0;
            for (int y = std::max(0, y0); y < std::min(b.height(), y1); ++y) {
                const uint8_t* row = b.data() + static_cast<size_t>(y) * b.stride();
                for (int x = std::max(0, x0); x < std::min(b.width(), x1); ++x) {
                    const uint8_t* px = row + x * 4;
                    if ((px[0] + px[1] + px[2]) / 3 < 128) ++n;
                }
            }
            return n;
        };

        // Text boxes in top-left origin points (from pdftotext -bbox): the form field value
        // "CANARY-FORM-VALUE" and, as a control that annotation drawing itself works, the free-text
        // annotation "CANARY-ANNOT-VISIBLE".
        const int fx0 = 72, fy0 = 275, fx1 = 210, fy1 = 291;
        const int ax0 = 72, ay0 = 171, ax1 = 246, ay1 = 189;

        auto whole = fpage->renderWholePage(1.0, 1.0, 0);
        if (!whole.isValid() || whole.width() != 612 || whole.height() != 792) {
            std::cerr << "[FAIL] Unexpected form fixture render size " << whole.width() << "x" << whole.height() << std::endl;
            return 1;
        }
        const int annotInk = darkIn(whole, ax0, ay0, ax1, ay1);
        const int formInk = darkIn(whole, fx0, fy0, fx1, fy1);
        if (annotInk < 100) {
            std::cerr << "[FAIL] Control failed: annotation ink=" << annotInk << std::endl;
            return 1;
        }
        if (formInk < 100) {
            std::cerr << "[FAIL] Form field value not rendered (whole page): ink=" << formInk
                      << " (annotation control ink=" << annotInk << ")" << std::endl;
            return 1;
        }

        // Tile path with a non-zero origin offset must place the field at the same spot
        auto tile = fpage->renderTile({0, 256, 300, 64}, 1.0, 1.0, 0);
        if (!tile.isValid() || darkIn(tile, fx0, fy0 - 256, fx1, fy1 - 256) < 100) {
            std::cerr << "[FAIL] Form field value not rendered / misplaced in offset tile" << std::endl;
            return 1;
        }

        // Rotated 90 degrees clockwise: (x, y) -> (H - y, x)
        auto rot = fpage->renderWholePage(1.0, 1.0, 90);
        if (!rot.isValid() || darkIn(rot, 792 - fy1, fx0, 792 - fy0, fx1) < 100) {
            std::cerr << "[FAIL] Form field value not rendered / misplaced when rotated 90" << std::endl;
            return 1;
        }

        // The environment must be torn down cleanly while a page outlives its document object
        fdoc->close();
        auto afterClose = fpage->renderWholePage(0.5, 1.0, 0);
        if (!afterClose.isValid()) {
            std::cerr << "[FAIL] Page render failed after document object closed" << std::endl;
            return 1;
        }
        fpage.reset();

        std::cout << "  -> Passed: form field ink=" << formInk << " (annotation control=" << annotInk
                  << "); tile and rotated placement correct; clean teardown." << std::endl;
    }

    // Test 23: search result snippets (context text shown in the Search results panel)
    std::cout << "[TEST 23] Testing search result snippets..." << std::endl;
    {
        auto makePage = [](const std::u32string& s) {
            pdf::PageText p;
            p.pageIndex = 2;
            for (size_t i = 0; i < s.size(); ++i) {
                const double left = static_cast<double>(i * 6);
                p.chars.push_back({left, 0.0, left + 5.0, 12.0, s[i]});
            }
            return p;
        };
        const std::u32string body = U"Lorem ipsum dolor sit amet,   consecteturadipiscing\nelit sed do FOXY eiusmod tempor incididunt "
                                    U"ut labore et dolore magna aliqua enim ad minim veniam quis nostrud";
        auto page = makePage(body);

        auto hit = pdf::findTextInPage(page, QStringLiteral("foxy"), false);
        if (hit.size() != 1 || hit[0].snippet.isEmpty()) {
            std::cerr << "[FAIL] Search hit has no snippet." << std::endl;
            return 1;
        }
        const auto& h = hit[0];
        if (h.snippetMatchStart < 0 || h.snippetMatchLength != 4 ||
            h.snippet.mid(h.snippetMatchStart, h.snippetMatchLength) != QStringLiteral("FOXY")) {
            std::cerr << "[FAIL] Snippet highlight does not cover the hit: '" << h.snippet.toStdString() << "' @"
                      << h.snippetMatchStart << "+" << h.snippetMatchLength << std::endl;
            return 1;
        }
        if (h.snippet.contains(QChar(u'\n')) || h.snippet.contains(QStringLiteral("  "))) {
            std::cerr << "[FAIL] Snippet whitespace was not collapsed: '" << h.snippet.toStdString() << "'" << std::endl;
            return 1;
        }
        if (!h.snippet.startsWith(QChar(0x2026)) || !h.snippet.endsWith(QChar(0x2026))) {
            std::cerr << "[FAIL] Snippet cut mid-page must carry ellipses: '" << h.snippet.toStdString() << "'" << std::endl;
            return 1;
        }
        if (h.snippet.size() > pdf::MAX_SEARCH_SNIPPET_CHARS + 2) {
            std::cerr << "[FAIL] Snippet exceeds the bound." << std::endl;
            return 1;
        }

        // Hit at the very start / end of the page: no ellipsis on that side
        auto startHit = pdf::findTextInPage(page, QStringLiteral("lorem"), false);
        if (startHit.size() != 1 || startHit[0].snippet.startsWith(QChar(0x2026)) || startHit[0].snippetMatchStart != 0) {
            std::cerr << "[FAIL] Snippet for a hit at page start is wrong: '" << startHit[0].snippet.toStdString() << "'" << std::endl;
            return 1;
        }
        auto endHit = pdf::findTextInPage(page, QStringLiteral("nostrud"), false);
        if (endHit.size() != 1 || endHit[0].snippet.endsWith(QChar(0x2026)) ||
            endHit[0].snippet.mid(endHit[0].snippetMatchStart, endHit[0].snippetMatchLength) != QStringLiteral("nostrud")) {
            std::cerr << "[FAIL] Snippet for a hit at page end is wrong." << std::endl;
            return 1;
        }

        // A hit longer than the snippet cap still yields a bounded snippet with a valid range
        const std::u32string longText(600, U'x');
        auto longPage = makePage(longText);
        auto longHit = pdf::findTextInPage(longPage, QString(500, QChar(u'x')), false);
        if (longHit.size() != 1 || longHit[0].snippet.size() > pdf::MAX_SEARCH_SNIPPET_CHARS + 2 ||
            longHit[0].snippetMatchStart < 0 ||
            longHit[0].snippetMatchStart + longHit[0].snippetMatchLength > longHit[0].snippet.size()) {
            std::cerr << "[FAIL] Over-long hit produced an unbounded or inconsistent snippet." << std::endl;
            return 1;
        }

        // Supplementary-plane characters are not split
        const std::u32string emoji = U"abc \U0001F600\U0001F600 target \U0001F600 end";
        auto emojiPage = makePage(emoji);
        auto emojiHit = pdf::findTextInPage(emojiPage, QStringLiteral("target"), false);
        if (emojiHit.size() != 1 ||
            emojiHit[0].snippet.mid(emojiHit[0].snippetMatchStart, emojiHit[0].snippetMatchLength) != QStringLiteral("target")) {
            std::cerr << "[FAIL] Snippet with supplementary characters is inconsistent." << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: snippets carry the hit, collapse whitespace, use ellipses only where text was cut, stay bounded." << std::endl;
    }

    // --- TEST 24: Descriptor-backed document loading (loadFromDescriptor) & pread streaming ---
    std::cout << "[TEST 24] Testing descriptor-backed document loading and pread streaming path..." << std::endl;
    {
        auto doc = pdf::createDocument();
        // 1. Invalid fd handling
        auto errBad = doc->loadFromDescriptor(-1, "", true);
        if (errBad == pdf::DocumentError::None) {
            std::cerr << "[FAIL] Expected failure on invalid fd -1, got None" << std::endl;
            return 1;
        }

        // 2. Valid fd loading (buffered heap path <= 512 MiB)
#ifdef _WIN32
        int fd1 = _open(samplePath.c_str(), _O_RDONLY | _O_BINARY);
#else
        int fd1 = ::open(samplePath.c_str(), O_RDONLY | O_CLOEXEC);
#endif
        if (fd1 < 0) {
            std::cerr << "[FAIL] Failed to open " << samplePath << " for descriptor test" << std::endl;
            return 1;
        }
        auto errFd1 = doc->loadFromDescriptor(fd1, "", true);
        if (errFd1 != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load document from descriptor: " << static_cast<int>(errFd1) << std::endl;
            return 1;
        }
        if (doc->pageCount() <= 0) {
            std::cerr << "[FAIL] Expected at least 1 page from descriptor document, got " << doc->pageCount() << std::endl;
            return 1;
        }
        auto page0 = doc->getPage(0);
        if (!page0) {
            std::cerr << "[FAIL] Failed to get page 0 from descriptor document" << std::endl;
            return 1;
        }
        auto buf1 = page0->renderWholePage(1.0, 1.0);
        if (!buf1.isValid() || buf1.width() <= 0 || buf1.height() <= 0) {
            std::cerr << "[FAIL] Failed to render page 0 from descriptor document" << std::endl;
            return 1;
        }

        // 3. Forced pread streaming path (threshold = 0)
        pdf::PdfiumDocument::setDescriptorStreamThresholdForTesting(0);
        auto streamDoc = pdf::createDocument();
#ifdef _WIN32
        int fd2 = _open(samplePath.c_str(), _O_RDONLY | _O_BINARY);
#else
        int fd2 = ::open(samplePath.c_str(), O_RDONLY | O_CLOEXEC);
#endif
        if (fd2 < 0) {
            pdf::PdfiumDocument::resetDescriptorStreamThresholdForTesting();
            std::cerr << "[FAIL] Failed to open " << samplePath << " for streaming descriptor test" << std::endl;
            return 1;
        }
        auto errFd2 = streamDoc->loadFromDescriptor(fd2, "", true);
        pdf::PdfiumDocument::resetDescriptorStreamThresholdForTesting();

        if (errFd2 != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Failed to load document via pread streaming path: " << static_cast<int>(errFd2) << std::endl;
            return 1;
        }
        if (streamDoc->pageCount() != doc->pageCount()) {
            std::cerr << "[FAIL] Page count mismatch on streaming descriptor: expected " << doc->pageCount()
                      << ", got " << streamDoc->pageCount() << std::endl;
            return 1;
        }
        auto streamPage0 = streamDoc->getPage(0);
        if (!streamPage0) {
            std::cerr << "[FAIL] Failed to get page 0 from streaming descriptor document" << std::endl;
            return 1;
        }
        auto buf2 = streamPage0->renderWholePage(1.0, 1.0);
        if (!buf2.isValid() || buf2.width() != buf1.width() || buf2.height() != buf1.height()) {
            std::cerr << "[FAIL] Render mismatch on streaming descriptor document" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: loadFromDescriptor correctly handled invalid fd, buffered load, and pread streaming." << std::endl;
    }


    // Test 25: Annotation listing and hit-testing on annots_forms.pdf
    std::cout << "[TEST 25] Testing annotation listing and hit-testing (FreeText, Square, Text, Popup, Link, Widgets)..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        const std::string formPath = root + "/tests/fixtures/redaction/annots_forms.pdf";

        auto doc = pdf::createDocument();
        if (!doc || doc->loadFromFile(formPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 25: Cannot open form fixture " << formPath << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 25: Page 0 is null" << std::endl;
            return 1;
        }

        auto annots = page->listAnnotations();
        if (annots.size() < 6) {
            std::cerr << "[FAIL] Test 25: Expected at least 6 annotations, found " << annots.size() << std::endl;
            return 1;
        }

        bool foundFreeText = false;
        bool foundSquare = false;
        bool foundTextNote = false;
        bool foundPopup = false;
        bool foundLink = false;
        bool foundWidget = false;

        for (const auto& a : annots) {
            if (a.subtype == pdf::AnnotationSubtype::FreeText && a.contents.contains("CANARY-ANNOT-CONTENTS")) {
                foundFreeText = true;
                if (a.author != "CANARY-AUTHOR") {
                    std::cerr << "[FAIL] Test 25: FreeText author mismatch: " << a.author.toStdString() << std::endl;
                    return 1;
                }
            } else if (a.subtype == pdf::AnnotationSubtype::Square && a.contents.contains("visible blue box")) {
                foundSquare = true;
            } else if (a.subtype == pdf::AnnotationSubtype::Text && a.contents.contains("CANARY-NOTE")) {
                foundTextNote = true;
                if (a.author != "CANARY-NOTE-AUTHOR") {
                    std::cerr << "[FAIL] Test 25: Note author mismatch: " << a.author.toStdString() << std::endl;
                    return 1;
                }
            } else if (a.subtype == pdf::AnnotationSubtype::Popup && a.contents.contains("CANARY-POPUP")) {
                foundPopup = true;
            } else if (a.subtype == pdf::AnnotationSubtype::Link && a.uri == "https://canary-uri.example/CANARY-URI") {
                foundLink = true;
            } else if (a.subtype == pdf::AnnotationSubtype::Widget) {
                foundWidget = true;
            }
        }

        if (!foundFreeText || !foundSquare || !foundTextNote || !foundPopup || !foundLink || !foundWidget) {
            std::cerr << "[FAIL] Test 25: Missing annotation subtype! free=" << foundFreeText
                      << " sq=" << foundSquare << " note=" << foundTextNote
                      << " popup=" << foundPopup << " link=" << foundLink
                      << " widget=" << foundWidget << std::endl;
            return 1;
        }

        // Test hit-testing
        pdf::AnnotationItem hitItem;
        if (!page->hitTestAnnotation(100.0, 615.0, hitItem)) {
            std::cerr << "[FAIL] Test 25: Hit test at (100, 615) inside FreeText missed" << std::endl;
            return 1;
        }
        if (hitItem.subtype != pdf::AnnotationSubtype::FreeText) {
            std::cerr << "[FAIL] Test 25: Hit item subtype is not FreeText: " << static_cast<int>(hitItem.subtype) << std::endl;
            return 1;
        }

        if (!page->hitTestAnnotation(100.0, 210.0, hitItem)) {
            std::cerr << "[FAIL] Test 25: Hit test at (100, 210) inside Link missed" << std::endl;
            return 1;
        }
        if (hitItem.subtype != pdf::AnnotationSubtype::Link || hitItem.uri != "https://canary-uri.example/CANARY-URI") {
            std::cerr << "[FAIL] Test 25: Hit link URI mismatch: " << hitItem.uri.toStdString() << std::endl;
            return 1;
        }

        if (page->hitTestAnnotation(10.0, 10.0, hitItem)) {
            std::cerr << "[FAIL] Test 25: Hit test at (10, 10) unexpectedly succeeded on subtype "
                      << static_cast<int>(hitItem.subtype) << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: annotation listing and hit-testing correctly extracted all subtypes and links." << std::endl;
    }

    // Test 26: Widget double-draw check
    std::cout << "[TEST 26] Testing widget double-draw invariant (FPDF_ANNOT does not double-render with drawFormFields)..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        const std::string formPath = root + "/tests/fixtures/redaction/annots_forms.pdf";

        auto doc = pdf::createDocument();
        if (!doc || doc->loadFromFile(formPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 26: Cannot open form fixture " << formPath << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 26: Page 0 is null" << std::endl;
            return 1;
        }

        // Form field box: [72, 275, 210, 291]
        const int fx0 = 72, fy0 = 275, fx1 = 210, fy1 = 291;

        auto whole = page->renderWholePage(1.0, 1.0, 0);
        if (!whole.isValid()) {
            std::cerr << "[FAIL] Test 26: Whole page render failed" << std::endl;
            return 1;
        }

        auto countDark = [](const pdf::PixelBuffer& b, int x0, int y0, int x1, int y1) {
            int n = 0;
            for (int y = std::max(0, y0); y < std::min(b.height(), y1); ++y) {
                const uint8_t* row = b.data() + static_cast<size_t>(y) * b.stride();
                for (int x = std::max(0, x0); x < std::min(b.width(), x1); ++x) {
                    const uint8_t* px = row + x * 4;
                    if ((px[0] + px[1] + px[2]) / 3 < 128) ++n;
                }
            }
            return n;
        };

        const int wholeInk = countDark(whole, fx0, fy0, fx1, fy1);
        // Single-pass rendering of "CANARY-FORM-VALUE" produces ~363 dark pixels
        if (wholeInk < 300 || wholeInk > 420) {
            std::cerr << "[FAIL] Test 26: Form field ink count " << wholeInk
                      << " indicates missing or double-rendered widget appearance" << std::endl;
            return 1;
        }

        // Now render through the tile pipeline covering the form field
        auto tile = page->renderTile({0, 256, 300, 64}, 1.0, 1.0, 0);
        if (!tile.isValid()) {
            std::cerr << "[FAIL] Test 26: Tile render failed" << std::endl;
            return 1;
        }

        const int tileInk = countDark(tile, fx0, fy0 - 256, fx1, fy1 - 256);
        // Tile ink should match whole page ink within font rasterizer subpixel anti-aliasing delta (< 5%)
        const int delta = std::abs(tileInk - wholeInk);
        if (delta > 20) {
            std::cerr << "[FAIL] Test 26: Tile vs whole-page widget ink mismatch: tile=" << tileInk
                      << " whole=" << wholeInk << " delta=" << delta << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: widget appearances render cleanly in a single pass without double-draw artifacts." << std::endl;
    }

    // Test 27: Multi-line text markup annotations with quad-points and sub-quad hit testing
    std::cout << "[TEST 27] Testing multi-line text markup annotations with quad-points and sub-quad hit testing..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 27: Cannot create temp dir" << std::endl;
            return 1;
        }
        const std::string markupPdfPath = tempDir.filePath("markup_quads.pdf").toStdString();

        {
            std::string pdf;
            pdf += "%PDF-1.4\n";
            std::vector<size_t> offsets;
            auto addObj = [&](int num, const std::string& c) {
                offsets.push_back(pdf.size());
                pdf += std::to_string(num) + " 0 obj\n" + c + "\nendobj\n";
            };
            addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
            addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
            addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Annots [4 0 R] >>");
            addObj(4, "<< /Type /Annot /Subtype /Highlight /Rect [100 650 300 720] "
                      "/Contents (Multi-line highlight text) /T (Reviewer) /NM (highlight-001) "
                      "/C [1 1 0] "
                      "/QuadPoints [100 720 300 720 100 700 300 700  100 670 250 670 100 650 250 650] >>");
            size_t xref = pdf.size();
            pdf += "xref\n0 5\n0000000000 65535 f \n";
            for (int i = 1; i <= 4; ++i) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offsets[i - 1]);
                pdf += buf;
            }
            pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%%%EOF\n";

            std::ofstream out(markupPdfPath, std::ios::binary);
            out.write(pdf.data(), pdf.size());
            out.close();
        }

        auto doc = pdf::createDocument();
        if (!doc || doc->loadFromFile(markupPdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 27: Failed to load synthetic markup fixture" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 27: Page 0 is null" << std::endl;
            return 1;
        }

        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 27: Expected 1 annotation, got " << annots.size() << std::endl;
            return 1;
        }
        const auto& item = annots[0];
        if (item.subtype != pdf::AnnotationSubtype::Highlight) {
            std::cerr << "[FAIL] Test 27: Expected Highlight subtype, got " << static_cast<int>(item.subtype) << std::endl;
            return 1;
        }
        if (item.quadPoints.size() != 2) {
            std::cerr << "[FAIL] Test 27: Expected 2 quads, got " << item.quadPoints.size() << std::endl;
            return 1;
        }
        if (item.contents != "Multi-line highlight text" || item.author != "Reviewer" || item.name != "highlight-001") {
            std::cerr << "[FAIL] Test 27: Metadata mismatch: " << item.contents.toStdString() << std::endl;
            return 1;
        }

        pdf::AnnotationItem hit;
        if (!page->hitTestAnnotation(150.0, 710.0, hit)) {
            std::cerr << "[FAIL] Test 27: Point inside Quad 1 missed" << std::endl;
            return 1;
        }

        if (!page->hitTestAnnotation(150.0, 660.0, hit)) {
            std::cerr << "[FAIL] Test 27: Point inside Quad 2 missed" << std::endl;
            return 1;
        }

        if (page->hitTestAnnotation(150.0, 685.0, hit)) {
            std::cerr << "[FAIL] Test 27: Point in gap between quads should NOT hit markup" << std::endl;
            return 1;
        }

        if (page->hitTestAnnotation(50.0, 710.0, hit)) {
            std::cerr << "[FAIL] Test 27: Point outside rect should miss" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: QuadPoints correctly parsed and precise sub-quad hit testing verified." << std::endl;
    }

    // Test 28: Rotated non-rectangular quad hit-testing and oversized annotation text memory-safety
    std::cout << "[TEST 28] Testing rotated non-rectangular quad hit-testing and oversized annotation safety..." << std::endl;
    {
        // 1. Direct geometric unit tests on rotated quad (diamond rotated 45 degrees)
        // Vertices: Top (100, 200), Right (150, 150), Bottom (100, 100), Left (50, 150)
        // PDF Quad order: p1=(100, 200) TL, p2=(150, 150) TR, p3=(50, 150) BL, p4=(100, 100) BR
        pdf::AnnotationQuad diamond{100.0, 200.0, 150.0, 150.0, 50.0, 150.0, 100.0, 100.0};
        if (!diamond.isValid()) {
            std::cerr << "[FAIL] Test 28: Rotated quad should be valid" << std::endl;
            return 1;
        }

        // Center (100, 150) is strictly inside
        if (!diamond.contains(100.0, 150.0)) {
            std::cerr << "[FAIL] Test 28: Center of rotated quad missed" << std::endl;
            return 1;
        }

        // Corner of the axis-aligned bounding box (55, 195) is inside bbox [50..150, 100..200]
        // but strictly OUTSIDE the rotated diamond!
        // Previous AABB check returned true (false hit). Precise polygon test MUST return false.
        if (diamond.contains(55.0, 195.0)) {
            std::cerr << "[FAIL] Test 28: Bounding-box corner falsely reported as hit for rotated quad" << std::endl;
            return 1;
        }

        if (diamond.contains(145.0, 195.0) || diamond.contains(55.0, 105.0) || diamond.contains(145.0, 105.0)) {
            std::cerr << "[FAIL] Test 28: Other bbox corners falsely reported as hit for rotated quad" << std::endl;
            return 1;
        }

        // 2. Synthetic PDF with oversized annotation string (100 KiB)
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 28: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string longAnnotPdf = tempDir.filePath("oversized_annot.pdf").toStdString();
        std::string bigString(100 * 1024, 'X');
        std::string pdf;
        pdf += "%PDF-1.4\n";
        std::vector<size_t> offsets;
        auto addObj = [&](int num, const std::string& c) {
            offsets.push_back(pdf.size());
            pdf += std::to_string(num) + " 0 obj\n" + c + "\nendobj\n";
        };
        addObj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        addObj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        addObj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Annots [4 0 R] >>");
        addObj(4, "<< /Type /Annot /Subtype /Text /Rect [100 650 200 750] /Contents (" + bigString + ") >>");
        size_t xref = pdf.size();
        pdf += "xref\n0 5\n0000000000 65535 f \n";
        for (int i = 1; i <= 4; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offsets[i - 1]);
            pdf += buf;
        }
        pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";

        std::ofstream out(longAnnotPdf, std::ios::binary);
        out.write(pdf.data(), pdf.size());
        out.close();

        auto doc = pdf::createDocument();
        if (!doc || doc->loadFromFile(longAnnotPdf) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 28: Failed to load synthetic oversized annotation PDF" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 28: Failed to retrieve page 0" << std::endl;
            return 1;
        }
        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 28: Expected 1 annotation, found " << annots.size() << std::endl;
            return 1;
        }
        if (annots[0].contents.size() != 32768) {
            std::cerr << "[FAIL] Test 28: Expected oversized contents capped at 32768 chars, got "
                      << annots[0].contents.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: rotated non-rectangular quads reject false hits and oversized strings are safely read and capped." << std::endl;
    }

    // Test 29: Create highlight annotation with QuadPoints, /C, /F, /AP and verify listing & rendering
    std::cout << "[TEST 29] Testing highlight annotation creation with QuadPoints, color, flags, /AP..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 29: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string pdfPath = tempDir.filePath("test_highlight.pdf").toStdString();
        generateTextPdfFixture(pdfPath, "Highlight Test Document Content");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(pdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 29: Failed to load text fixture" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 29: Failed to get page 0" << std::endl;
            return 1;
        }

        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 0;
        hl.left = 50.0;
        hl.bottom = 750.0;
        hl.right = 250.0;
        hl.top = 780.0;
        hl.colorArgb = 0xFFFFFF00; // Yellow
        hl.hasColor = true;
        hl.flags = 4; // FPDF_ANNOT_FLAG_PRINT
        hl.contents = QStringLiteral("Sample highlight note");
        hl.author = QStringLiteral("Tester");
        hl.name = QStringLiteral("hl-test-29");
        pdf::AnnotationQuad quad{50.0, 780.0, 250.0, 780.0, 50.0, 750.0, 250.0, 750.0};
        hl.quadPoints.push_back(quad);

        bool added = page->addHighlightAnnotation(hl);
        if (!added) {
            std::cerr << "[FAIL] Test 29: addHighlightAnnotation returned false" << std::endl;
            return 1;
        }

        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 29: Expected 1 annotation listed after adding, got " << annots.size() << std::endl;
            return 1;
        }
        const auto& found = annots[0];
        if (found.subtype != pdf::AnnotationSubtype::Highlight) {
            std::cerr << "[FAIL] Test 29: Listed subtype is not Highlight" << std::endl;
            return 1;
        }
        if (found.contents != "Sample highlight note" || found.author != "Tester" || found.name != "hl-test-29") {
            std::cerr << "[FAIL] Test 29: Listed metadata does not match: " << found.contents.toStdString() << std::endl;
            return 1;
        }
        if (found.quadPoints.size() != 1) {
            std::cerr << "[FAIL] Test 29: Expected 1 quad point, got " << found.quadPoints.size() << std::endl;
            return 1;
        }

        pdf::AnnotationItem hitItem;
        if (!page->hitTestAnnotation(100.0, 765.0, hitItem)) {
            std::cerr << "[FAIL] Test 29: Hit test inside highlight quad failed" << std::endl;
            return 1;
        }
        if (page->hitTestAnnotation(10.0, 10.0, hitItem)) {
            std::cerr << "[FAIL] Test 29: Hit test outside highlight quad returned true" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Highlight annotation created, listed, and hit-tested successfully." << std::endl;
    }

    // Test 30: Save Pipeline: Incremental byte-prefix preservation vs Full rewrite
    std::cout << "[TEST 30] Testing save pipeline: incremental byte-prefix match vs full rewrite..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 30: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string originalPath = tempDir.filePath("original.pdf").toStdString();
        generateTextPdfFixture(originalPath, "Save Pipeline Verification Content");

        QFile origFile(QString::fromStdString(originalPath));
        if (!origFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 30: Cannot read original file" << std::endl;
            return 1;
        }
        QByteArray origBytes = origFile.readAll();
        origFile.close();

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(originalPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 30: Failed to load original document" << std::endl;
            return 1;
        }

        // Add highlight
        auto page = doc->getPage(0);
        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 0;
        hl.left = 50.0;
        hl.bottom = 750.0;
        hl.right = 200.0;
        hl.top = 770.0;
        hl.colorArgb = 0xFFFFFF00;
        hl.hasColor = true;
        hl.flags = 4;
        hl.contents = QStringLiteral("Saved Highlight");
        hl.quadPoints.push_back({50.0, 770.0, 200.0, 770.0, 50.0, 750.0, 200.0, 750.0});
        page->addHighlightAnnotation(hl);

        // 1. Incremental save
        const std::string incPath = tempDir.filePath("saved_inc.pdf").toStdString();
#ifdef _WIN32
        int incFd = ::_open(incPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int incFd = ::open(incPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (incFd < 0) {
            std::cerr << "[FAIL] Test 30: Failed to open incremental temp file" << std::endl;
            return 1;
        }
        uint64_t bytesWrittenInc = 0;
        bool incOk = doc->saveAsCopy(incFd, true, bytesWrittenInc, nullptr);
        if (!incOk || bytesWrittenInc <= static_cast<uint64_t>(origBytes.size())) {
            std::cerr << "[FAIL] Test 30: Incremental save failed or wrote fewer bytes than original" << std::endl;
            return 1;
        }

        // Check byte-prefix: output MUST start with original bytes exactly!
        QFile incFile(QString::fromStdString(incPath));
        if (!incFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 30: Failed to read saved incremental file" << std::endl;
            return 1;
        }
        QByteArray incBytes = incFile.readAll();
        incFile.close();

        if (incBytes.size() <= origBytes.size()) {
            std::cerr << "[FAIL] Test 30: Incremental file size smaller than or equal to original" << std::endl;
            return 1;
        }
        if (!incBytes.startsWith(origBytes)) {
            std::cerr << "[FAIL] Test 30: Incremental save violated byte-prefix preservation invariant!" << std::endl;
            return 1;
        }

        // Verify incremental output can be loaded and read by a fresh document
        auto docFresh = pdf::createDocument();
        if (docFresh->loadFromFile(incPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 30: Fresh document failed to load incremental saved file" << std::endl;
            return 1;
        }
        auto pageFresh = docFresh->getPage(0);
        auto annotsFresh = pageFresh->listAnnotations();
        if (annotsFresh.size() != 1 || annotsFresh[0].contents != "Saved Highlight") {
            std::cerr << "[FAIL] Test 30: Incremental save did not persist annotation correctly" << std::endl;
            return 1;
        }

        // 2. Full rewrite save
        const std::string fullPath = tempDir.filePath("saved_full.pdf").toStdString();
#ifdef _WIN32
        int fullFd = ::_open(fullPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int fullFd = ::open(fullPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        uint64_t bytesWrittenFull = 0;
        bool fullOk = doc->saveAsCopy(fullFd, false, bytesWrittenFull, nullptr);
        if (!fullOk || bytesWrittenFull == 0) {
            std::cerr << "[FAIL] Test 30: Full rewrite save failed" << std::endl;
            return 1;
        }

        QFile fullFile(QString::fromStdString(fullPath));
        if (!fullFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 30: Cannot read full rewrite file" << std::endl;
            return 1;
        }
        QByteArray fullBytes = fullFile.readAll();
        fullFile.close();

        if (!fullBytes.startsWith("%PDF-")) {
            std::cerr << "[FAIL] Test 30: Full rewrite did not start with PDF magic header" << std::endl;
            return 1;
        }
        if (fullBytes.startsWith(origBytes)) {
            std::cerr << "[FAIL] Test 30: Full rewrite unexpectedly preserved original byte prefix" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Incremental save preserves byte prefix; full rewrite generates valid clean PDF." << std::endl;
    }

    // Test 31: Redaction Interplay: redact page containing annotation
    std::cout << "[TEST 31] Testing redaction interplay: annotations under redacted region..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 31: Failed to create temp dir" << std::endl;
            return 1;
        }
        const std::string redactPdfPath = tempDir.filePath("redact_annot.pdf").toStdString();
        generateTextPdfFixture(redactPdfPath, "Top Secret Text to Redact");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(redactPdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 31: Failed to load fixture" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);

        // Add highlight over the secret text
        pdf::AnnotationItem hl;
        hl.subtype = pdf::AnnotationSubtype::Highlight;
        hl.pageIndex = 0;
        hl.left = 50.0;
        hl.bottom = 750.0;
        hl.right = 300.0;
        hl.top = 800.0;
        hl.colorArgb = 0xFFFFFF00;
        hl.hasColor = true;
        hl.contents = QStringLiteral("Secret Highlight Note");
        hl.quadPoints.push_back({50.0, 800.0, 300.0, 800.0, 50.0, 750.0, 300.0, 750.0});
        page->addHighlightAnnotation(hl);

        // Save doc to disk first
        const std::string annotatedPath = tempDir.filePath("annotated_for_redact.pdf").toStdString();
#ifdef _WIN32
        int fd = ::_open(annotatedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int fd = ::open(annotatedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        uint64_t bytesWritten = 0;
        doc->saveAsCopy(fd, true, bytesWritten, nullptr);

        QFile f(QString::fromStdString(annotatedPath));
        if (!f.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 31: Failed to read annotated file" << std::endl;
            return 1;
        }
        QByteArray pdfBytes = f.readAll();
        f.close();

        std::vector<pdf::redact::PageRedactions> redactions;
        pdf::redact::PageRedactions pr;
        pr.pageIndex = 0;
        pr.rects.push_back(pdf::redact::Rect{50.0, 40.0, 300.0, 100.0});
        redactions.push_back(pr);

        pdf::redact::Options opts;
        opts.dpi = 150.0;
        opts.edgeGrowPx = 1;
        auto result = pdf::redact::redactDocument(reinterpret_cast<const uint8_t*>(pdfBytes.constData()),
                                                  static_cast<size_t>(pdfBytes.size()),
                                                  "", redactions, opts);
        if (!result.ok()) {
            std::cerr << "[FAIL] Test 31: redactDocument failed: " << result.message << std::endl;
            return 1;
        }

        const std::string outRedactedPath = tempDir.filePath("redacted_out.pdf").toStdString();
        QFile outFile(QString::fromStdString(outRedactedPath));
        if (!outFile.open(QIODevice::WriteOnly)) {
            std::cerr << "[FAIL] Test 31: Failed to write redacted output" << std::endl;
            return 1;
        }
        outFile.write(reinterpret_cast<const char*>(result.pdf.data()), static_cast<qint64>(result.pdf.size()));
        outFile.close();

        auto docRedacted = pdf::createDocument();
        if (docRedacted->loadFromFile(outRedactedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 31: Failed to reload redacted document" << std::endl;
            return 1;
        }
        auto pageRedacted = docRedacted->getPage(0);
        auto remainingAnnots = pageRedacted->listAnnotations();
        if (!remainingAnnots.empty()) {
            std::cerr << "[FAIL] Test 31: Redacted document has " << remainingAnnots.size() << " surviving annotations!" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Redaction cleanly eliminates annotations and burns in raster." << std::endl;
    }

    // Test 32: EditLog Undo/Redo, Dirty tracking, and Monotonic command IDs
    std::cout << "[TEST 32] Testing EditLog undo/redo, dirty tracking, and monotonic command IDs..." << std::endl;
    {
        pdf::EditLog log;
        if (log.canUndo() || log.canRedo() || log.isDirty()) {
            std::cerr << "[FAIL] Test 32: New EditLog initial state incorrect" << std::endl;
            return 1;
        }

        pdf::AnnotationItem hl1;
        hl1.name = QStringLiteral("annot-1");
        uint64_t id1 = log.recordAddAnnotation(0, hl1);
        if (id1 != 1 || !log.canUndo() || log.canRedo() || !log.isDirty()) {
            std::cerr << "[FAIL] Test 32: State after recordAddAnnotation 1 incorrect" << std::endl;
            return 1;
        }

        log.markSaved();
        if (log.isDirty()) {
            std::cerr << "[FAIL] Test 32: isDirty() should be false after markSaved()" << std::endl;
            return 1;
        }

        pdf::AnnotationItem hl2;
        hl2.name = QStringLiteral("annot-2");
        uint64_t id2 = log.recordAddAnnotation(0, hl2);
        if (id2 != 2 || !log.isDirty()) {
            std::cerr << "[FAIL] Test 32: Second command should have ID 2 and make log dirty" << std::endl;
            return 1;
        }

        // Test undo
        pdf::EditCommand undone;
        if (!log.undo(undone) || undone.id != 2 || !log.canRedo() || log.isDirty()) {
            std::cerr << "[FAIL] Test 32: Undo failed or dirty state wrong (should match saved state)" << std::endl;
            return 1;
        }

        // Test redo
        pdf::EditCommand redone;
        if (!log.redo(redone) || redone.id != 2 || log.canRedo() || !log.isDirty()) {
            std::cerr << "[FAIL] Test 32: Redo failed or dirty state wrong" << std::endl;
            return 1;
        }

        // Truncate redo stack by undoing then adding a new command
        log.undo(undone);
        pdf::AnnotationItem hl3;
        hl3.name = QStringLiteral("annot-3");
        uint64_t id3 = log.recordAddAnnotation(0, hl3);
        if (id3 != 3 || log.canRedo() || !log.isDirty()) {
            std::cerr << "[FAIL] Test 32: New command did not truncate redo stack or set ID 3" << std::endl;
            return 1;
        }

        auto active = log.activeCommands();
        if (active.size() != 2 || active[0].id != 1 || active[1].id != 3) {
            std::cerr << "[FAIL] Test 32: Active commands list mismatch" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: EditLog undo/redo, dirty tracking, and monotonic IDs verified." << std::endl;
    }

    // Test 33: Milestone M3: Text Markup Annotations (Underline, StrikeOut, Squiggly)
    std::cout << "[TEST 33] Testing text markup annotations (Underline, StrikeOut, Squiggly)..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 33: Failed to create temp dir" << std::endl;
            return 1;
        }

        const std::string pdfPath = tempDir.filePath("markup_test.pdf").toStdString();
        generateTextPdfFixture(pdfPath, "Text Markup Test: Underline StrikeOut Squiggly");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(pdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 33: Failed to load fixture" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 33: Failed to get page 0" << std::endl;
            return 1;
        }

        // 1. Underline
        pdf::AnnotationItem ul;
        ul.subtype = pdf::AnnotationSubtype::Underline;
        ul.pageIndex = 0;
        ul.left = 50.0; ul.bottom = 750.0; ul.right = 150.0; ul.top = 770.0;
        ul.colorArgb = 0xFF00AA00; // Green
        ul.hasColor = true;
        ul.flags = 4;
        ul.contents = QStringLiteral("Underline Annotation");
        ul.name = QStringLiteral("ul-test-33");
        ul.quadPoints.push_back({50.0, 770.0, 150.0, 770.0, 50.0, 750.0, 150.0, 750.0});

        if (!page->addMarkupAnnotation(ul)) {
            std::cerr << "[FAIL] Test 33: addMarkupAnnotation failed for Underline" << std::endl;
            return 1;
        }

        // 2. StrikeOut
        pdf::AnnotationItem so;
        so.subtype = pdf::AnnotationSubtype::StrikeOut;
        so.pageIndex = 0;
        so.left = 160.0; so.bottom = 750.0; so.right = 260.0; so.top = 770.0;
        so.colorArgb = 0xFFFF0000; // Red
        so.hasColor = true;
        so.flags = 4;
        so.contents = QStringLiteral("StrikeOut Annotation");
        so.name = QStringLiteral("so-test-33");
        so.quadPoints.push_back({160.0, 770.0, 260.0, 770.0, 160.0, 750.0, 260.0, 750.0});

        if (!page->addMarkupAnnotation(so)) {
            std::cerr << "[FAIL] Test 33: addMarkupAnnotation failed for StrikeOut" << std::endl;
            return 1;
        }

        // 3. Squiggly
        pdf::AnnotationItem sq;
        sq.subtype = pdf::AnnotationSubtype::Squiggly;
        sq.pageIndex = 0;
        sq.left = 270.0; sq.bottom = 750.0; sq.right = 370.0; sq.top = 770.0;
        sq.colorArgb = 0xFFFF00FF; // Magenta
        sq.hasColor = true;
        sq.flags = 4;
        sq.contents = QStringLiteral("Squiggly Annotation");
        sq.name = QStringLiteral("sq-test-33");
        sq.quadPoints.push_back({270.0, 770.0, 370.0, 770.0, 270.0, 750.0, 370.0, 750.0});

        if (!page->addMarkupAnnotation(sq)) {
            std::cerr << "[FAIL] Test 33: addMarkupAnnotation failed for Squiggly" << std::endl;
            return 1;
        }

        // Verify all 3 annotations listed
        auto annots = page->listAnnotations();
        if (annots.size() != 3) {
            std::cerr << "[FAIL] Test 33: Expected 3 annotations listed, got " << annots.size() << std::endl;
            return 1;
        }

        bool foundUl = false, foundSo = false, foundSq = false;
        for (const auto& a : annots) {
            if (a.subtype == pdf::AnnotationSubtype::Underline && a.name == "ul-test-33") foundUl = true;
            if (a.subtype == pdf::AnnotationSubtype::StrikeOut && a.name == "so-test-33") foundSo = true;
            if (a.subtype == pdf::AnnotationSubtype::Squiggly && a.name == "sq-test-33") foundSq = true;
        }
        if (!foundUl || !foundSo || !foundSq) {
            std::cerr << "[FAIL] Test 33: Missing expected annotation subtypes in listed annotations" << std::endl;
            return 1;
        }

        // Hit testing
        pdf::AnnotationItem hit;
        if (!page->hitTestAnnotation(100.0, 760.0, hit) || hit.subtype != pdf::AnnotationSubtype::Underline) {
            std::cerr << "[FAIL] Test 33: Underline hit test failed" << std::endl;
            return 1;
        }
        if (!page->hitTestAnnotation(200.0, 760.0, hit) || hit.subtype != pdf::AnnotationSubtype::StrikeOut) {
            std::cerr << "[FAIL] Test 33: StrikeOut hit test failed" << std::endl;
            return 1;
        }
        if (!page->hitTestAnnotation(300.0, 760.0, hit) || hit.subtype != pdf::AnnotationSubtype::Squiggly) {
            std::cerr << "[FAIL] Test 33: Squiggly hit test failed" << std::endl;
            return 1;
        }

        // Incremental save and verify preservation
        const std::string savedPath = tempDir.filePath("markup_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 33: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t written = 0;
        if (!doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 33: saveAsCopy failed" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and check annotations
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 33: Failed to reopen saved file" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        if (!freshPage) {
            std::cerr << "[FAIL] Test 33: Failed to get page 0 in fresh document" << std::endl;
            return 1;
        }
        auto freshAnnots = freshPage->listAnnotations();
        if (freshAnnots.size() != 3) {
            std::cerr << "[FAIL] Test 33: Expected 3 annotations in reopened document, got " << freshAnnots.size() << std::endl;
            return 1;
        }

        // Verify removeAnnotationByName
        int removed = page->removeAnnotationByName(QStringLiteral("so-test-33"));
        if (removed != 1) {
            std::cerr << "[FAIL] Test 33: removeAnnotationByName did not remove exactly 1 annotation" << std::endl;
            return 1;
        }
        auto afterRemove = page->listAnnotations();
        if (afterRemove.size() != 2) {
            std::cerr << "[FAIL] Test 33: Expected 2 annotations after removal, got " << afterRemove.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Underline, StrikeOut, Squiggly creation, hit-test, incremental save, and removal verified." << std::endl;
    }

    // Test 34: Milestone M3: Text Note Annotations (/Text, sticky notes)
    std::cout << "[TEST 34] Testing Text Note annotations (/Text, sticky note)..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 34: Failed to create temp dir" << std::endl;
            return 1;
        }

        const std::string pdfPath = tempDir.filePath("text_note_test.pdf").toStdString();
        generateTextPdfFixture(pdfPath, "Text Note Test: Sticky Notes");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(pdfPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 34: Failed to load fixture" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 34: Failed to get page 0" << std::endl;
            return 1;
        }

        pdf::AnnotationItem note;
        note.subtype = pdf::AnnotationSubtype::Text;
        note.pageIndex = 0;
        note.left = 100.0;
        note.bottom = 676.0;
        note.right = 124.0;
        note.top = 700.0;
        note.colorArgb = 0xFFFFD700; // Gold / Yellow
        note.hasColor = true;
        note.flags = 4;
        note.contents = QStringLiteral("This is a test sticky note.");
        note.author = QStringLiteral("TestAuthor");
        note.name = QStringLiteral("note-test-34");

        if (!page->addTextAnnotation(note)) {
            std::cerr << "[FAIL] Test 34: addTextAnnotation failed" << std::endl;
            return 1;
        }

        // Verify listed
        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 34: Expected 1 annotation listed, got " << annots.size() << std::endl;
            return 1;
        }
        if (annots[0].subtype != pdf::AnnotationSubtype::Text ||
            annots[0].name != "note-test-34" ||
            annots[0].contents != "This is a test sticky note." ||
            annots[0].author != "TestAuthor") {
            std::cerr << "[FAIL] Test 34: Annotation properties mismatch" << std::endl;
            return 1;
        }

        // Hit testing
        pdf::AnnotationItem hit;
        if (!page->hitTestAnnotation(112.0, 688.0, hit) || hit.subtype != pdf::AnnotationSubtype::Text || hit.name != "note-test-34") {
            std::cerr << "[FAIL] Test 34: Hit test inside note rect failed" << std::endl;
            return 1;
        }
        if (page->hitTestAnnotation(50.0, 50.0, hit)) {
            std::cerr << "[FAIL] Test 34: Hit test outside note rect unexpectedly succeeded" << std::endl;
            return 1;
        }

        // Incremental save and verify preservation
        const std::string savedPath = tempDir.filePath("text_note_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 34: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t written = 0;
        if (!doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 34: saveAsCopy failed" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and check annotations
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 34: Failed to reopen saved file" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        if (!freshPage) {
            std::cerr << "[FAIL] Test 34: Failed to get page 0 in fresh document" << std::endl;
            return 1;
        }
        auto freshAnnots = freshPage->listAnnotations();
        if (freshAnnots.size() != 1 ||
            freshAnnots[0].subtype != pdf::AnnotationSubtype::Text ||
            freshAnnots[0].contents != "This is a test sticky note.") {
            std::cerr << "[FAIL] Test 34: Reopened annotations mismatch" << std::endl;
            return 1;
        }

        // Verify removeAnnotationByName
        int removed = page->removeAnnotationByName(QStringLiteral("note-test-34"));
        if (removed != 1) {
            std::cerr << "[FAIL] Test 34: removeAnnotationByName did not remove exactly 1 annotation" << std::endl;
            return 1;
        }
        auto afterRemove = page->listAnnotations();
        if (!afterRemove.empty()) {
            std::cerr << "[FAIL] Test 34: Expected 0 annotations after removal, got " << afterRemove.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Text Note (/Text) creation, listing, hit-test, incremental save, and removal verified." << std::endl;
    }

    // --- Test 35: Geometric Annotations (/Square and /Circle) ---
    std::cout << "Test 35: Geometric Annotations (/Square and /Circle)..." << std::endl;
    {
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 35: Failed to create tempDir" << std::endl;
            return 1;
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 35: loadFromFile failed" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 35: getPage(0) failed" << std::endl;
            return 1;
        }

        pdf::AnnotationItem square;
        square.subtype = pdf::AnnotationSubtype::Square;
        square.pageIndex = 0;
        square.left = 100.0; square.bottom = 600.0; square.right = 200.0; square.top = 700.0;
        square.colorArgb = 0xFFFF0000; // Red
        square.hasColor = true;
        square.flags = 4;
        square.name = QStringLiteral("square-test-35");
        square.contents = QStringLiteral("Square annotation contents");
        square.author = QStringLiteral("GeometryTester");

        if (!page->addGeometricAnnotation(square, 2.0)) {
            std::cerr << "[FAIL] Test 35: addGeometricAnnotation (Square) failed" << std::endl;
            return 1;
        }

        pdf::AnnotationItem circle;
        circle.subtype = pdf::AnnotationSubtype::Circle;
        circle.pageIndex = 0;
        circle.left = 250.0; circle.bottom = 600.0; circle.right = 350.0; circle.top = 700.0;
        circle.colorArgb = 0xFF0000FF; // Blue
        circle.hasColor = true;
        circle.flags = 4;
        circle.borderWidth = 3.5;
        circle.name = QStringLiteral("circle-test-35");
        circle.contents = QStringLiteral("Circle annotation contents");
        circle.author = QStringLiteral("GeometryTester");

        if (!page->addGeometricAnnotation(circle, 3.5)) {
            std::cerr << "[FAIL] Test 35: addGeometricAnnotation (Circle) failed" << std::endl;
            return 1;
        }

        // Verify listed
        auto annots = page->listAnnotations();
        if (annots.size() != 2) {
            std::cerr << "[FAIL] Test 35: Expected 2 annotations listed, got " << annots.size() << std::endl;
            return 1;
        }
        bool foundSquare = false, foundCircle = false;
        for (const auto& a : annots) {
            if (a.subtype == pdf::AnnotationSubtype::Square && a.name == "square-test-35") {
                foundSquare = true;
                if (std::abs(a.borderWidth - 2.0) > 0.01) {
                    std::cerr << "[FAIL] Test 35: Square borderWidth mismatch" << std::endl;
                    return 1;
                }
            } else if (a.subtype == pdf::AnnotationSubtype::Circle && a.name == "circle-test-35") {
                foundCircle = true;
                if (std::abs(a.borderWidth - 3.5) > 0.01) {
                    std::cerr << "[FAIL] Test 35: Circle borderWidth mismatch" << std::endl;
                    return 1;
                }
            }
        }
        if (!foundSquare || !foundCircle) {
            std::cerr << "[FAIL] Test 35: Square or Circle missing in listed annotations" << std::endl;
            return 1;
        }

        // Hit testing
        pdf::AnnotationItem hit;
        // Unfilled shapes are selected by their outline (see Test 40), not by the empty space inside them.
        if (!page->hitTestAnnotation(101.0, 650.0, hit) || hit.subtype != pdf::AnnotationSubtype::Square || hit.name != "square-test-35") {
            std::cerr << "[FAIL] Test 35: Hit test on the square outline failed" << std::endl;
            return 1;
        }
        if (!page->hitTestAnnotation(349.0, 650.0, hit) || hit.subtype != pdf::AnnotationSubtype::Circle || hit.name != "circle-test-35") {
            std::cerr << "[FAIL] Test 35: Hit test on the circle outline failed" << std::endl;
            return 1;
        }
        if (page->hitTestAnnotation(150.0, 650.0, hit) || page->hitTestAnnotation(300.0, 650.0, hit)) {
            std::cerr << "[FAIL] Test 35: Hit test in the empty interior of a shape unexpectedly succeeded" << std::endl;
            return 1;
        }
        if (page->hitTestAnnotation(50.0, 50.0, hit)) {
            std::cerr << "[FAIL] Test 35: Hit test outside rects unexpectedly succeeded" << std::endl;
            return 1;
        }

        // Incremental save and verify preservation
        const std::string savedPath = tempDir.filePath("geometric_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 35: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t written = 0;
        if (!doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 35: saveAsCopy failed" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and check annotations
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 35: Failed to reopen saved file" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        if (!freshPage) {
            std::cerr << "[FAIL] Test 35: Failed to get page 0 in fresh document" << std::endl;
            return 1;
        }
        auto freshAnnots = freshPage->listAnnotations();
        if (freshAnnots.size() != 2) {
            std::cerr << "[FAIL] Test 35: Reopened annotations size mismatch, expected 2, got " << freshAnnots.size() << std::endl;
            return 1;
        }

        // Verify removeAnnotationByName
        int removedSquare = page->removeAnnotationByName(QStringLiteral("square-test-35"));
        int removedCircle = page->removeAnnotationByName(QStringLiteral("circle-test-35"));
        if (removedSquare != 1 || removedCircle != 1) {
            std::cerr << "[FAIL] Test 35: removeAnnotationByName did not remove expected counts" << std::endl;
            return 1;
        }
        auto afterRemove = page->listAnnotations();
        if (!afterRemove.empty()) {
            std::cerr << "[FAIL] Test 35: Expected 0 annotations after removal, got " << afterRemove.size() << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Geometric annotations (/Square and /Circle) add, list, hit-test, save, and removal verified." << std::endl;
    }

    // --- Test 36: Square/Circle reject non-finite, oversized and degenerate rectangles ---
    std::cout << "Test 36: Geometric annotations reject hostile rectangles..." << std::endl;
    {
        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 36: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 36: getPage(0) failed" << std::endl;
            return 1;
        }
        struct Rc { const char* label; double l, b, r, t; };
        const Rc bad[] = {
            {"float overflow", -1e39, -1e39, 1e39, 1e39},
            {"huge", -1e30, -1e30, 1e30, 1e30},
            {"zero size", 50, 50, 50, 50},
            {"hairline", 50, 50, 50.1, 90},
            {"reversed x", 100, 50, 50, 90},
            {"reversed y", 50, 90, 100, 50},
            {"reversed both", 100, 90, 50, 50},
        };
        for (const auto& rc : bad) {
            pdf::AnnotationItem a;
            a.subtype = pdf::AnnotationSubtype::Circle;
            a.pageIndex = 0;
            a.left = rc.l; a.bottom = rc.b; a.right = rc.r; a.top = rc.t;
            a.colorArgb = 0xFF00FF00; a.hasColor = true; a.flags = 4;
            a.name = QStringLiteral("hostile-36");
            if (page->addGeometricAnnotation(a, 2.0)) {
                std::cerr << "[FAIL] Test 36: accepted hostile rectangle: " << rc.label << std::endl;
                return 1;
            }
        }
        if (!page->listAnnotations().empty()) {
            std::cerr << "[FAIL] Test 36: a rejected rectangle left an annotation behind" << std::endl;
            return 1;
        }
        pdf::AnnotationItem good;
        good.subtype = pdf::AnnotationSubtype::Square;
        good.pageIndex = 0;
        good.left = 100; good.bottom = 600; good.right = 200; good.top = 700;
        good.colorArgb = 0xFFFF0000; good.hasColor = true; good.flags = 4;
        good.name = QStringLiteral("good-36");
        if (!page->addGeometricAnnotation(good, 2.0)) {
            std::cerr << "[FAIL] Test 36: a normal rectangle was rejected" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: hostile rectangles rejected, normal rectangle accepted." << std::endl;
    }

    // --- Test 37: Ink Annotations (/Ink) add, list, hit-test, save, reload and hostile bounds ---
    std::cout << "Test 37: Ink Annotations (/Ink) normal lifecycle and hostile bounds..." << std::endl;
    {
        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 37: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 37: getPage(0) failed" << std::endl;
            return 1;
        }

        // 1. Hostile bounds verification
        {
            // A. Non-finite points (NaN)
            pdf::AnnotationItem badNan;
            badNan.subtype = pdf::AnnotationSubtype::Ink;
            badNan.pageIndex = 0;
            badNan.name = QStringLiteral("bad-nan");
            badNan.inkStrokes = {{{100.0, 100.0}, {std::numeric_limits<double>::quiet_NaN(), 150.0}}};
            if (page->addInkAnnotation(badNan, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted stroke with NaN coordinate" << std::endl;
                return 1;
            }

            // B. Non-finite points (Inf)
            pdf::AnnotationItem badInf;
            badInf.subtype = pdf::AnnotationSubtype::Ink;
            badInf.pageIndex = 0;
            badInf.name = QStringLiteral("bad-inf");
            badInf.inkStrokes = {{{100.0, 100.0}, {std::numeric_limits<double>::infinity(), 150.0}}};
            if (page->addInkAnnotation(badInf, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted stroke with Inf coordinate" << std::endl;
                return 1;
            }

            // C. Extreme coordinates (> 1e6)
            pdf::AnnotationItem badExt;
            badExt.subtype = pdf::AnnotationSubtype::Ink;
            badExt.pageIndex = 0;
            badExt.name = QStringLiteral("bad-ext");
            badExt.inkStrokes = {{{100.0, 100.0}, {1.5e6, 150.0}}};
            if (page->addInkAnnotation(badExt, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted stroke with coordinate > 1e6" << std::endl;
                return 1;
            }

            // D. Empty stroke inside inkStrokes
            pdf::AnnotationItem badEmptyStroke;
            badEmptyStroke.subtype = pdf::AnnotationSubtype::Ink;
            badEmptyStroke.pageIndex = 0;
            badEmptyStroke.name = QStringLiteral("bad-empty-stroke");
            badEmptyStroke.inkStrokes = {{{100.0, 100.0}}, {}};
            if (page->addInkAnnotation(badEmptyStroke, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted empty stroke in stroke list" << std::endl;
                return 1;
            }

            // E. Over 256 strokes (> kMaxInkStrokes)
            pdf::AnnotationItem badTooManyStrokes;
            badTooManyStrokes.subtype = pdf::AnnotationSubtype::Ink;
            badTooManyStrokes.pageIndex = 0;
            badTooManyStrokes.name = QStringLiteral("bad-strokes-count");
            badTooManyStrokes.inkStrokes.resize(pdf::kMaxInkStrokes + 1);
            for (size_t s = 0; s < badTooManyStrokes.inkStrokes.size(); ++s) {
                badTooManyStrokes.inkStrokes[s] = {{100.0 + static_cast<double>(s), 100.0}};
            }
            if (page->addInkAnnotation(badTooManyStrokes, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted > 256 strokes" << std::endl;
                return 1;
            }

            // F. Over 100,000 points total (> kMaxInkPoints)
            pdf::AnnotationItem badTooManyPts;
            badTooManyPts.subtype = pdf::AnnotationSubtype::Ink;
            badTooManyPts.pageIndex = 0;
            badTooManyPts.name = QStringLiteral("bad-pts-count");
            badTooManyPts.inkStrokes.push_back(std::vector<pdf::AnnotationPoint>(pdf::kMaxInkPoints + 1, {100.0, 100.0}));
            if (page->addInkAnnotation(badTooManyPts, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted > 100,000 points" << std::endl;
                return 1;
            }

            // G. Empty inkStrokes list
            pdf::AnnotationItem badNoStrokes;
            badNoStrokes.subtype = pdf::AnnotationSubtype::Ink;
            badNoStrokes.pageIndex = 0;
            badNoStrokes.name = QStringLiteral("bad-no-strokes");
            if (page->addInkAnnotation(badNoStrokes, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted empty inkStrokes" << std::endl;
                return 1;
            }

            // H. Valid strokes with a finite but oversized caller-supplied /Rect
            pdf::AnnotationItem badRect;
            badRect.subtype = pdf::AnnotationSubtype::Ink;
            badRect.pageIndex = 0;
            badRect.name = QStringLiteral("bad-rect");
            badRect.left = -1.0e30;
            badRect.bottom = 90.0;
            badRect.right = 1.0e30;
            badRect.top = 110.0;
            badRect.inkStrokes = {{{100.0, 100.0}, {120.0, 110.0}}};
            if (page->addInkAnnotation(badRect, 2.0)) {
                std::cerr << "[FAIL] Test 37: Accepted valid strokes with oversized /Rect" << std::endl;
                return 1;
            }

            // Verify none of the hostile attempts created an annotation
            if (!page->listAnnotations().empty()) {
                std::cerr << "[FAIL] Test 37: Rejected hostile input left orphan annotations behind!" << std::endl;
                return 1;
            }
        }

        // 2. Normal Ink lifecycle
        pdf::AnnotationItem ink;
        ink.subtype = pdf::AnnotationSubtype::Ink;
        ink.pageIndex = 0;
        ink.colorArgb = 0xFFFF00FF; // Magenta
        ink.hasColor = true;
        ink.flags = 4;
        ink.borderWidth = 3.0;
        ink.name = QStringLiteral("ink-test-37");
        ink.contents = QStringLiteral("Handwritten signature note");
        ink.author = QStringLiteral("InkTester");

        // Stroke 1: triangle-ish path (100, 100) -> (120, 150) -> (140, 100)
        // Stroke 2: straight segment (200, 200) -> (250, 250)
        ink.inkStrokes = {
            {{100.0, 100.0}, {120.0, 150.0}, {140.0, 100.0}},
            {{200.0, 200.0}, {250.0, 250.0}}
        };

        if (!page->addInkAnnotation(ink, 3.0)) {
            std::cerr << "[FAIL] Test 37: addInkAnnotation failed for valid multi-stroke ink" << std::endl;
            return 1;
        }

        // Verify listed
        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 37: Expected 1 annotation, got " << annots.size() << std::endl;
            return 1;
        }
        const auto& listed = annots[0];
        if (listed.subtype != pdf::AnnotationSubtype::Ink || listed.name != "ink-test-37") {
            std::cerr << "[FAIL] Test 37: Listed annotation subtype or name mismatch" << std::endl;
            return 1;
        }
        if (std::abs(listed.borderWidth - 3.0) > 0.01) {
            std::cerr << "[FAIL] Test 37: Listed borderWidth mismatch: expected 3.0, got " << listed.borderWidth << std::endl;
            return 1;
        }
        if (listed.inkStrokes.size() != 2) {
            std::cerr << "[FAIL] Test 37: Listed inkStrokes count mismatch: expected 2, got " << listed.inkStrokes.size() << std::endl;
            return 1;
        }
        if (listed.inkStrokes[0].size() != 3 || listed.inkStrokes[1].size() != 2) {
            std::cerr << "[FAIL] Test 37: Listed stroke points count mismatch" << std::endl;
            return 1;
        }
        if (std::abs(listed.inkStrokes[0][1].x - 120.0) > 0.01 || std::abs(listed.inkStrokes[0][1].y - 150.0) > 0.01) {
            std::cerr << "[FAIL] Test 37: Listed stroke point coordinate mismatch" << std::endl;
            return 1;
        }

        // Proximity Hit Testing:
        // Hit margin is max(5.0, 3.0/2.0) = 5.0 pt
        pdf::AnnotationItem hit;
        // On stroke 1 vertex (120, 150)
        if (!page->hitTestAnnotation(120.0, 150.0, hit) || hit.name != "ink-test-37") {
            std::cerr << "[FAIL] Test 37: Proximity hit test on stroke vertex failed" << std::endl;
            return 1;
        }
        // Near stroke 1 segment (110.0, 125.0) - mid of (100, 100) and (120, 150)
        if (!page->hitTestAnnotation(110.0, 125.0, hit) || hit.name != "ink-test-37") {
            std::cerr << "[FAIL] Test 37: Proximity hit test on stroke midpoint failed" << std::endl;
            return 1;
        }
        // Slightly offset by 3pt from segment -> within 5pt margin -> HIT
        if (!page->hitTestAnnotation(113.0, 125.0, hit) || hit.name != "ink-test-37") {
            std::cerr << "[FAIL] Test 37: Proximity hit test within 3pt of stroke segment failed" << std::endl;
            return 1;
        }
        // Offset by 20pt from segment -> MISS
        if (page->hitTestAnnotation(135.0, 140.0, hit)) {
            std::cerr << "[FAIL] Test 37: Hit test 20pt away from stroke unexpectedly hit" << std::endl;
            return 1;
        }
        // Far away inside bounding box gap between strokes (170, 170) -> MISS
        if (page->hitTestAnnotation(170.0, 170.0, hit)) {
            std::cerr << "[FAIL] Test 37: Hit test in gap between strokes unexpectedly hit" << std::endl;
            return 1;
        }

        // Incremental save and verify persistence
        QTemporaryDir tempDir;
        const std::string savedPath = tempDir.filePath("ink_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 37: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t written = 0;
        if (!doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 37: saveAsCopy failed" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and check annotations
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 37: Failed to reload saved ink PDF" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        if (!freshPage) {
            std::cerr << "[FAIL] Test 37: Failed to get page 0 in fresh document" << std::endl;
            return 1;
        }
        auto freshAnnots = freshPage->listAnnotations();
        if (freshAnnots.size() != 1) {
            std::cerr << "[FAIL] Test 37: Reopened annotations size mismatch: expected 1, got " << freshAnnots.size() << std::endl;
            return 1;
        }
        if (freshAnnots[0].subtype != pdf::AnnotationSubtype::Ink || freshAnnots[0].inkStrokes.size() != 2) {
            std::cerr << "[FAIL] Test 37: Reopened annotation content mismatch" << std::endl;
            return 1;
        }

        // Verify removeAnnotationByName
        int removedCount = page->removeAnnotationByName(QStringLiteral("ink-test-37"));
        if (removedCount != 1) {
            std::cerr << "[FAIL] Test 37: removeAnnotationByName returned " << removedCount << ", expected 1" << std::endl;
            return 1;
        }
        if (!page->listAnnotations().empty()) {
            std::cerr << "[FAIL] Test 37: Annotation still present after removal" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Ink annotations (/Ink) add, list, stroke proximity hit-test, save, reload, removal and hostile bounds verified." << std::endl;
    }

    // --- Test 38: FreeText Annotations (/FreeText) lifecycle and hostile bounds ---
    std::cout << "Test 38: FreeText Annotations (/FreeText) lifecycle and hostile bounds..." << std::endl;
    {
        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 38: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 38: getPage(0) failed" << std::endl;
            return 1;
        }

        // 1. Hostile input tests
        {
            // A. NaN in bounds
            pdf::AnnotationItem badNan;
            badNan.subtype = pdf::AnnotationSubtype::FreeText;
            badNan.pageIndex = 0;
            badNan.left = 100.0; badNan.bottom = std::numeric_limits<double>::quiet_NaN(); badNan.right = 300.0; badNan.top = 650.0;
            badNan.contents = QStringLiteral("bad nan");
            if (page->addFreeTextAnnotation(badNan, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted NaN bounds" << std::endl;
                return 1;
            }

            // B. Inf in bounds
            pdf::AnnotationItem badInf;
            badInf.subtype = pdf::AnnotationSubtype::FreeText;
            badInf.pageIndex = 0;
            badInf.left = 100.0; badInf.bottom = 600.0; badInf.right = std::numeric_limits<double>::infinity(); badInf.top = 650.0;
            badInf.contents = QStringLiteral("bad inf");
            if (page->addFreeTextAnnotation(badInf, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted Inf bounds" << std::endl;
                return 1;
            }

            // C. Extreme bounds (> 1e6)
            pdf::AnnotationItem badExt;
            badExt.subtype = pdf::AnnotationSubtype::FreeText;
            badExt.pageIndex = 0;
            badExt.left = -1e30; badExt.bottom = 600.0; badExt.right = 1e30; badExt.top = 650.0;
            badExt.contents = QStringLiteral("bad extreme");
            if (page->addFreeTextAnnotation(badExt, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted extreme bounds > 1e6" << std::endl;
                return 1;
            }

            // D. Inverted bounds (right <= left)
            pdf::AnnotationItem badInvX;
            badInvX.subtype = pdf::AnnotationSubtype::FreeText;
            badInvX.pageIndex = 0;
            badInvX.left = 300.0; badInvX.bottom = 600.0; badInvX.right = 100.0; badInvX.top = 650.0;
            badInvX.contents = QStringLiteral("bad inverted x");
            if (page->addFreeTextAnnotation(badInvX, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted inverted x bounds" << std::endl;
                return 1;
            }

            // E. Inverted bounds (top <= bottom)
            pdf::AnnotationItem badInvY;
            badInvY.subtype = pdf::AnnotationSubtype::FreeText;
            badInvY.pageIndex = 0;
            badInvY.left = 100.0; badInvY.bottom = 650.0; badInvY.right = 300.0; badInvY.top = 600.0;
            badInvY.contents = QStringLiteral("bad inverted y");
            if (page->addFreeTextAnnotation(badInvY, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted inverted y bounds" << std::endl;
                return 1;
            }

            // F. Hairline bounds (< 0.5 pt)
            pdf::AnnotationItem badHairline;
            badHairline.subtype = pdf::AnnotationSubtype::FreeText;
            badHairline.pageIndex = 0;
            badHairline.left = 100.0; badHairline.bottom = 600.0; badHairline.right = 100.2; badHairline.top = 650.0;
            badHairline.contents = QStringLiteral("bad hairline");
            if (page->addFreeTextAnnotation(badHairline, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted hairline bounds" << std::endl;
                return 1;
            }

            // G. Empty contents
            pdf::AnnotationItem badEmpty;
            badEmpty.subtype = pdf::AnnotationSubtype::FreeText;
            badEmpty.pageIndex = 0;
            badEmpty.left = 100.0; badEmpty.bottom = 600.0; badEmpty.right = 300.0; badEmpty.top = 650.0;
            badEmpty.contents = QString();
            if (page->addFreeTextAnnotation(badEmpty, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted empty contents" << std::endl;
                return 1;
            }

            // H. Oversized contents (> 32,768 UTF-16 code units)
            pdf::AnnotationItem badOversized;
            badOversized.subtype = pdf::AnnotationSubtype::FreeText;
            badOversized.pageIndex = 0;
            badOversized.left = 100.0; badOversized.bottom = 600.0; badOversized.right = 300.0; badOversized.top = 650.0;
            badOversized.contents = QString(32769, QLatin1Char('A'));
            if (page->addFreeTextAnnotation(badOversized, 12.0)) {
                std::cerr << "[FAIL] Test 38: Accepted oversized contents > 32768 chars" << std::endl;
                return 1;
            }

            // Verify none of the hostile attempts created an annotation
            if (!page->listAnnotations().empty()) {
                std::cerr << "[FAIL] Test 38: Rejected hostile input left orphan annotations behind!" << std::endl;
                return 1;
            }
        }

        // 2. Normal FreeText lifecycle
        pdf::AnnotationItem ft;
        ft.subtype = pdf::AnnotationSubtype::FreeText;
        ft.pageIndex = 0;
        ft.left = 100.0; ft.bottom = 600.0; ft.right = 300.0; ft.top = 650.0;
        ft.contents = QStringLiteral("Sample FreeText Box");
        ft.author = QStringLiteral("FreeTextTester");
        ft.name = QStringLiteral("ft-test-38");
        ft.colorArgb = 0xFF003366; // Dark blue
        ft.hasColor = true;
        ft.flags = 4;
        ft.fontSize = 14.0;

        if (!page->addFreeTextAnnotation(ft, 14.0)) {
            std::cerr << "[FAIL] Test 38: addFreeTextAnnotation failed for valid FreeText" << std::endl;
            return 1;
        }

        // Verify listed
        auto annots = page->listAnnotations();
        if (annots.size() != 1) {
            std::cerr << "[FAIL] Test 38: Expected 1 annotation, got " << annots.size() << std::endl;
            return 1;
        }
        const auto& listed = annots[0];
        if (listed.subtype != pdf::AnnotationSubtype::FreeText || listed.name != "ft-test-38" ||
            listed.contents != "Sample FreeText Box") {
            std::cerr << "[FAIL] Test 38: Listed annotation properties mismatch" << std::endl;
            return 1;
        }
        // The font size is not a border width: a FreeText that asked for no border must not get a /Border.
        if (std::abs(listed.borderWidth) > 1e-6) {
            std::cerr << "[FAIL] Test 38: FreeText got a " << listed.borderWidth << " pt border from its font size" << std::endl;
            return 1;
        }

        // Hit testing
        pdf::AnnotationItem hit;
        if (!page->hitTestAnnotation(150.0, 625.0, hit) || hit.subtype != pdf::AnnotationSubtype::FreeText || hit.name != "ft-test-38") {
            std::cerr << "[FAIL] Test 38: Hit test inside FreeText rect failed" << std::endl;
            return 1;
        }
        if (page->hitTestAnnotation(50.0, 50.0, hit)) {
            std::cerr << "[FAIL] Test 38: Hit test outside rect unexpectedly succeeded" << std::endl;
            return 1;
        }

        // Incremental save and verify persistence
        QTemporaryDir tempDir;
        const std::string savedPath = tempDir.filePath("freetext_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 38: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t written = 0;
        if (!doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 38: saveAsCopy failed" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and check annotations
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 38: Failed to reload saved FreeText PDF" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        if (!freshPage) {
            std::cerr << "[FAIL] Test 38: Failed to get page 0 in fresh document" << std::endl;
            return 1;
        }
        auto freshAnnots = freshPage->listAnnotations();
        if (freshAnnots.size() != 1) {
            std::cerr << "[FAIL] Test 38: Reopened annotations size mismatch: expected 1, got " << freshAnnots.size() << std::endl;
            return 1;
        }
        if (freshAnnots[0].subtype != pdf::AnnotationSubtype::FreeText || freshAnnots[0].contents != "Sample FreeText Box") {
            std::cerr << "[FAIL] Test 38: Reopened annotation content mismatch" << std::endl;
            return 1;
        }

        // Verify removeAnnotationByName
        int removedCount = page->removeAnnotationByName(QStringLiteral("ft-test-38"));
        if (removedCount != 1) {
            std::cerr << "[FAIL] Test 38: removeAnnotationByName returned " << removedCount << ", expected 1" << std::endl;
            return 1;
        }
        if (!page->listAnnotations().empty()) {
            std::cerr << "[FAIL] Test 38: Annotation still present after removal" << std::endl;
            return 1;
        }

        // A border that is asked for explicitly is kept, whatever the font size is.
        pdf::AnnotationItem framed = ft;
        framed.name = QStringLiteral("ft-test-38-framed");
        framed.fontSize = 20.0;
        framed.borderWidth = 3.0;
        if (!page->addFreeTextAnnotation(framed, 20.0)) {
            std::cerr << "[FAIL] Test 38: addFreeTextAnnotation failed for a framed FreeText" << std::endl;
            return 1;
        }
        const auto framedList = page->listAnnotations();
        if (framedList.size() != 1 || std::abs(framedList[0].borderWidth - 3.0) > 1e-3) {
            std::cerr << "[FAIL] Test 38: an explicit FreeText border of 3 pt was not kept" << std::endl;
            return 1;
        }
        page->removeAnnotationByName(QStringLiteral("ft-test-38-framed"));

        std::cout << "  -> Passed: FreeText annotations (/FreeText) add, list, hit-test, save, reload, removal and hostile bounds verified." << std::endl;
    }

    // --- Test 39: FreeText must not paint an opaque block (its /C is the background fill, not the text colour) ---
    std::cout << "Test 39: FreeText box leaves the page visible and draws text..." << std::endl;
    {
        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 39: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 39: getPage(0) failed" << std::endl;
            return 1;
        }
        pdf::AnnotationItem ft;
        ft.subtype = pdf::AnnotationSubtype::FreeText;
        ft.pageIndex = 0;
        ft.left = 50; ft.bottom = 600; ft.right = 300; ft.top = 640;
        ft.contents = QStringLiteral("Hello FreeText");
        ft.colorArgb = 0xFF000000; ft.hasColor = true; ft.flags = 4;
        ft.name = QStringLiteral("freetext-39");
        if (!page->addFreeTextAnnotation(ft, 12.0)) {
            std::cerr << "[FAIL] Test 39: addFreeTextAnnotation failed" << std::endl;
            return 1;
        }
        pdf::PixelBuffer buf = page->renderWholePage(1.0, 1.0);
        if (!buf.isValid() || buf.data() == nullptr) {
            std::cerr << "[FAIL] Test 39: render failed" << std::endl;
            return 1;
        }
        // Interior of the box (inset 4 px), in device pixels with the origin at the top-left.
        const int x0 = 54, x1 = 296;
        const int y0 = buf.height() - 640 + 4, y1 = buf.height() - 600 - 4;
        int dark = 0, light = 0;
        for (int y = y0; y < y1; ++y) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(buf.data() + y * buf.stride());
            for (int x = x0; x < x1; ++x) {
                const uint32_t px = row[x];
                const int lum = (static_cast<int>(px & 0xFF) + static_cast<int>((px >> 8) & 0xFF) + static_cast<int>((px >> 16) & 0xFF)) / 3;
                (lum < 100 ? dark : light)++;
            }
        }
        const int total = dark + light;
        if (total <= 0 || dark > total / 2) {
            std::cerr << "[FAIL] Test 39: FreeText painted an opaque block over its text (dark=" << dark << " of " << total << ")" << std::endl;
            return 1;
        }
        if (dark < 20) {
            std::cerr << "[FAIL] Test 39: no text pixels were drawn inside the FreeText box (dark=" << dark << ")" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: FreeText shows its text over a transparent background." << std::endl;
    }

    // --- Test 40: Square/Circle are selected by their outline, not by their empty interior ---
    std::cout << "Test 40: Square/Circle hit-testing follows the outline unless the shape is filled..." << std::endl;
    {
        // 40a: pure geometry on an unfilled rectangle 100..200 x 600..700 with a 2 pt stroke.
        pdf::AnnotationItem sq;
        sq.subtype = pdf::AnnotationSubtype::Square;
        sq.left = 100; sq.bottom = 600; sq.right = 200; sq.top = 700;
        sq.borderWidth = 2.0;
        struct Probe { double x, y; bool hit; const char* what; };
        const Probe sqProbes[] = {
            {101, 650, true, "left edge"}, {199, 650, true, "right edge"}, {150, 601, true, "bottom edge"},
            {150, 699, true, "top edge"}, {100, 600, true, "corner"}, {98.5, 650, true, "just outside the stroke"},
            {150, 650, false, "centre of the empty rectangle"}, {120, 620, false, "inside, away from the stroke"},
            {95, 650, false, "well outside"}, {150, 710, false, "above"},
        };
        for (const auto& p : sqProbes) {
            if (sq.contains(p.x, p.y) != p.hit) {
                std::cerr << "[FAIL] Test 40a Square " << p.what << " expected " << (p.hit ? "hit" : "miss") << std::endl;
                return 1;
            }
        }
        pdf::AnnotationItem sqFilled = sq;
        sqFilled.interiorFilled = true;
        if (!sqFilled.contains(150, 650) || sqFilled.contains(95, 650)) {
            std::cerr << "[FAIL] Test 40a filled Square must hit inside and miss outside" << std::endl;
            return 1;
        }
        pdf::AnnotationItem tiny = sq;
        tiny.left = 10; tiny.right = 16; tiny.bottom = 10; tiny.top = 16;   // narrower than the stroke band
        if (!tiny.contains(13, 13)) {
            std::cerr << "[FAIL] Test 40a a tiny Square must stay selectable" << std::endl;
            return 1;
        }

        // 40b: circle inscribed in 250..350 x 600..700 (radius 50, centre 300,650) and an ellipse 200 x 100.
        pdf::AnnotationItem ci;
        ci.subtype = pdf::AnnotationSubtype::Circle;
        ci.left = 250; ci.bottom = 600; ci.right = 350; ci.top = 700;
        ci.borderWidth = 2.0;
        const Probe ciProbes[] = {
            {349, 650, true, "3 o'clock on the circle"}, {300, 699, true, "12 o'clock on the circle"},
            {251, 650, true, "9 o'clock on the circle"}, {300, 601, true, "6 o'clock on the circle"},
            {300, 650, false, "centre of the empty circle"}, {320, 650, false, "inside, away from the stroke"},
            {251, 601, false, "corner of the bounding box (outside the circle)"}, {349, 699, false, "far corner"},
        };
        for (const auto& p : ciProbes) {
            if (ci.contains(p.x, p.y) != p.hit) {
                std::cerr << "[FAIL] Test 40b Circle " << p.what << " expected " << (p.hit ? "hit" : "miss") << std::endl;
                return 1;
            }
        }
        pdf::AnnotationItem ciFilled = ci;
        ciFilled.interiorFilled = true;
        if (!ciFilled.contains(300, 650) || ciFilled.contains(251, 601)) {
            std::cerr << "[FAIL] Test 40b filled Circle must hit the middle but not the box corner" << std::endl;
            return 1;
        }
        pdf::AnnotationItem ell = ci;
        ell.left = 100; ell.right = 300; ell.bottom = 200; ell.top = 300;   // 200 wide, 100 tall, centre 200,250
        if (!ell.contains(299, 250) || !ell.contains(200, 299) || ell.contains(200, 250) || ell.contains(110, 210)) {
            std::cerr << "[FAIL] Test 40b ellipse outline hit-test is wrong" << std::endl;
            return 1;
        }

        // 40c: shapes read from a file: /IC decides whether the inside is clickable.
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        auto sdoc = pdf::createDocument();
        if (sdoc->loadFromFile(root + "/tests/fixtures/shapes_filled_and_empty.pdf") != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 40c cannot open the shapes fixture" << std::endl;
            return 1;
        }
        auto spage = sdoc->getPage(0);
        if (!spage) {
            std::cerr << "[FAIL] Test 40c getPage(0) failed" << std::endl;
            return 1;
        }
        const auto listed = spage->listAnnotations();
        std::map<std::string, bool> filledByName;
        for (const auto& a : listed) {
            filledByName[a.name.toStdString()] = a.interiorFilled;
        }
        const std::pair<const char*, bool> expectFilled[] = {
            {"filled-square", true}, {"empty-square", false}, {"filled-circle", true},
            {"empty-circle", false}, {"clear-fill-square", false}, {"black-fill-square", true},
            {"empty-ic-square", false}, {"ap-filled-square", true}, {"ap-outline-square", false},
        };
        for (const auto& e : expectFilled) {
            auto it = filledByName.find(e.first);
            if (it == filledByName.end() || it->second != e.second) {
                std::cerr << "[FAIL] Test 40c interiorFilled wrong for " << e.first << std::endl;
                return 1;
            }
        }
        struct Hit { double x, y; const char* expectName; const char* what; };   // expectName == nullptr: no annotation
        const Hit hits[] = {
            {150, 650, "filled-square", "inside the filled square"},
            {350, 650, nullptr, "inside the empty square"},
            {301, 650, "empty-square", "on the empty square's outline"},
            {150, 450, "filled-circle", "middle of the filled circle"},
            {350, 450, nullptr, "middle of the empty circle"},
            {399, 450, "empty-circle", "on the empty circle's outline"},
            {150, 250, nullptr, "inside the square with a clear fill"},
            {350, 250, "black-fill-square", "inside the square filled with black"},
            {500, 250, nullptr, "inside the square with an empty /IC"},
            {500, 650, "ap-filled-square", "inside the square whose own appearance fills it"},
            {500, 450, nullptr, "inside the square whose own appearance only strokes it"},
            {451, 450, "ap-outline-square", "on the outline of the stroke-only square"},
        };
        for (const auto& h : hits) {
            pdf::AnnotationItem got;
            const bool hit = spage->hitTestAnnotation(h.x, h.y, got);
            const bool ok = h.expectName ? (hit && got.name == QString::fromLatin1(h.expectName)) : !hit;
            if (!ok) {
                std::cerr << "[FAIL] Test 40c " << h.what << ": got " << (hit ? got.name.toStdString() : std::string("nothing"))
                          << std::endl;
                return 1;
            }
        }

        // 40d: a rectangle drawn around a sticky note must not hide the note (the topmost hit used to win).
        auto doc40 = pdf::createDocument();
        if (doc40->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 40d loadFromFile failed" << std::endl;
            return 1;
        }
        auto page40 = doc40->getPage(0);
        pdf::AnnotationItem note;
        note.subtype = pdf::AnnotationSubtype::Text;
        note.pageIndex = 0;
        note.left = 138; note.bottom = 638; note.right = 162; note.top = 662;
        note.colorArgb = 0xFFFFD700; note.hasColor = true; note.flags = 4;
        note.contents = QStringLiteral("note under a rectangle");
        note.name = QStringLiteral("note-40d");
        pdf::AnnotationItem frame;
        frame.subtype = pdf::AnnotationSubtype::Square;
        frame.pageIndex = 0;
        frame.left = 100; frame.bottom = 600; frame.right = 200; frame.top = 700;
        frame.colorArgb = 0xFFFF0000; frame.hasColor = true; frame.flags = 4;
        frame.name = QStringLiteral("frame-40d");
        if (!page40 || !page40->addTextAnnotation(note) || !page40->addGeometricAnnotation(frame, 2.0)) {
            std::cerr << "[FAIL] Test 40d could not create the note and the rectangle" << std::endl;
            return 1;
        }
        pdf::AnnotationItem under;
        if (!page40->hitTestAnnotation(150, 650, under) || under.name != QStringLiteral("note-40d")) {
            std::cerr << "[FAIL] Test 40d the rectangle hides the note drawn under it (got "
                      << (under.name.isEmpty() ? std::string("nothing") : under.name.toStdString()) << ")" << std::endl;
            return 1;
        }
        pdf::AnnotationItem edge;
        if (!page40->hitTestAnnotation(101, 650, edge) || edge.name != QStringLiteral("frame-40d")) {
            std::cerr << "[FAIL] Test 40d the rectangle's own outline is not selectable" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: outline hit-testing, fill detection (own and PDFium-built appearances, /IC, clear fill) and note-under-rectangle verified." << std::endl;
    }

    // --- Test 41: a FreeText box can carry its text as glyph outlines; text the built-in font cannot draw is refused ---
    std::cout << "Test 41: FreeText from supplied outlines, and no silently dropped text without them..." << std::endl;
    {
        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) { pdf::AnnotationPathElement e; e.kind = k; e.x = x; e.y = y; return e; };
        const auto M = [&](double x, double y) { return el(Kind::MoveTo, x, y); };
        const auto L = [&](double x, double y) { return el(Kind::LineTo, x, y); };
        const auto C = [&](double x, double y) { return el(Kind::CurveTo, x, y); };

        // Box 100..300 x 600..660 (200 x 60 pt) with: a block with a hole (the hole wound the other way, as in
        // the letter "o"), and a circle of radius 8 at (250, 630) made of four cubic curves.
        std::vector<pdf::AnnotationPathElement> outline = {
            M(120, 620), L(180, 620), L(180, 640), L(120, 640),             // block, counter-clockwise
            M(140, 625), L(140, 635), L(160, 635), L(160, 625),             // hole, clockwise
            M(258, 630),
            C(258, 634.4), C(254.4, 638), C(250, 638),
            C(245.6, 638), C(242, 634.4), C(242, 630),
            C(242, 625.6), C(245.6, 622), C(250, 622),
            C(254.4, 622), C(258, 625.6), C(258, 630),
            // Two overlapping rectangles wound the same way (glyphs of some fonts overlap like this): the overlap
            // is part of the shape under the non-zero rule and must not turn into a hole.
            M(200, 645), L(230, 645), L(230, 655), L(200, 655),
            M(215, 645), L(245, 645), L(245, 655), L(215, 655),
        };
        pdf::AnnotationItem ft;
        ft.subtype = pdf::AnnotationSubtype::FreeText;
        ft.pageIndex = 0;
        ft.left = 100; ft.bottom = 600; ft.right = 300; ft.top = 660;
        ft.contents = QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85 Persian");   // Persian "salam" and Latin: Helvetica cannot draw it
        ft.colorArgb = 0xFF000000; ft.hasColor = true; ft.flags = 4;
        ft.fontSize = 12.0;
        ft.name = QStringLiteral("freetext-41");

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 41: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 41: getPage(0) failed" << std::endl;
            return 1;
        }
        const pdf::PixelBuffer before = page->renderWholePage(1.0, 1.0);
        if (!before.isValid()) {
            std::cerr << "[FAIL] Test 41: render before failed" << std::endl;
            return 1;
        }
        // Luminance at a point given in PDF user space (the page is rendered at 1 pixel per point).
        auto lum = [](const pdf::PixelBuffer& b, double x, double y) {
            const uint32_t px = reinterpret_cast<const uint32_t*>(b.data() + (b.height() - 1 - static_cast<int>(y)) * b.stride())[static_cast<int>(x)];
            return (static_cast<int>(px & 0xFF) + static_cast<int>((px >> 8) & 0xFF) + static_cast<int>((px >> 16) & 0xFF)) / 3;
        };
        // The probes must lie on blank paper for the checks to mean anything.
        const double probes[][2] = {{130, 630}, {150, 630}, {250, 630}, {290, 610}, {222, 650}, {110, 650}};
        for (const auto& p : probes) {
            if (lum(before, p[0], p[1]) < 240) {
                std::cerr << "[FAIL] Test 41: the sample page is not blank at (" << p[0] << ", " << p[1] << ")" << std::endl;
                return 1;
            }
        }

        // 41a: refused without outlines (Persian is not Latin-1), nothing is left behind.
        if (page->addFreeTextAnnotation(ft, 12.0) || !page->listAnnotations().empty()) {
            std::cerr << "[FAIL] Test 41a: Persian text without outlines was accepted (PDFium would drop it)" << std::endl;
            return 1;
        }
        pdf::AnnotationItem multiline = ft;
        multiline.contents = QStringLiteral("line one\nline two");
        if (page->addFreeTextAnnotation(multiline, 12.0) || !page->listAnnotations().empty()) {
            std::cerr << "[FAIL] Test 41a: a line break without outlines was accepted (PDFium would join the lines)" << std::endl;
            return 1;
        }
        pdf::AnnotationItem latin1 = ft;
        latin1.contents = QString::fromUtf8("Caf\xc3\xa9 \xc3\xbc");
        latin1.name = QStringLiteral("freetext-41-latin1");
        if (!page->addFreeTextAnnotation(latin1, 12.0)) {
            std::cerr << "[FAIL] Test 41a: Latin-1 text without outlines was refused" << std::endl;
            return 1;
        }
        page->removeAnnotationByName(QStringLiteral("freetext-41-latin1"));

        // 41b: hostile outlines are refused and leave nothing behind.
        const double nan = std::numeric_limits<double>::quiet_NaN();
        std::vector<std::pair<const char*, std::vector<pdf::AnnotationPathElement>>> hostile;
        hostile.push_back({"NaN coordinate", {M(120, 620), L(nan, 640)}});
        hostile.push_back({"does not start with a MoveTo", {L(120, 620), L(130, 630)}});
        hostile.push_back({"two curve points only", {M(120, 620), C(130, 630), C(140, 640)}});
        hostile.push_back({"a curve cut short by a line", {M(120, 620), C(130, 630), C(140, 640), L(150, 650)}});
        hostile.push_back({"a coordinate of 1e9", {M(120, 620), L(1.0e9, 640)}});
        std::vector<pdf::AnnotationPathElement> tooMany(pdf::kMaxTextOutlineElements + 1, L(130, 630));
        tooMany[0] = M(120, 620);
        hostile.push_back({"more elements than allowed", std::move(tooMany)});
        for (auto& h : hostile) {
            pdf::AnnotationItem bad = ft;
            bad.textOutline = h.second;
            if (page->addFreeTextAnnotation(bad, 12.0) || !page->listAnnotations().empty()) {
                std::cerr << "[FAIL] Test 41b: an outline with " << h.first << " was accepted" << std::endl;
                return 1;
            }
        }

        // 41c: the outline is what is drawn: ink in the block, none in the hole or outside the shapes.
        ft.textOutline = outline;
        if (!page->addFreeTextAnnotation(ft, 12.0)) {
            std::cerr << "[FAIL] Test 41c: addFreeTextAnnotation with outlines failed" << std::endl;
            return 1;
        }
        auto checkInk = [&](const pdf::PixelBuffer& after, const char* when) {
            if (!after.isValid()) {
                std::cerr << "[FAIL] Test 41c: render " << when << " failed" << std::endl;
                return false;
            }
            if (lum(after, 130, 630) > 60) {
                std::cerr << "[FAIL] Test 41c: the block is not drawn " << when << std::endl;
                return false;
            }
            if (lum(after, 150, 630) < 240) {
                std::cerr << "[FAIL] Test 41c: the hole of the block is filled " << when << " (non-zero winding expected)" << std::endl;
                return false;
            }
            if (lum(after, 250, 630) > 60) {
                std::cerr << "[FAIL] Test 41c: the curved shape is not drawn " << when << std::endl;
                return false;
            }
            if (lum(after, 222, 650) > 60) {
                std::cerr << "[FAIL] Test 41c: the overlap of two same-wound contours is not filled " << when << " (non-zero winding expected)" << std::endl;
                return false;
            }
            if (lum(after, 290, 610) < 240 || lum(after, 110, 650) < 240) {
                std::cerr << "[FAIL] Test 41c: ink where the outline has none " << when << std::endl;
                return false;
            }
            return true;
        };
        if (!checkInk(page->renderWholePage(1.0, 1.0), "after adding the box")) {
            return 1;
        }
        const auto listed = page->listAnnotations();
        if (listed.size() != 1 || listed[0].contents != ft.contents) {
            std::cerr << "[FAIL] Test 41c: the Persian /Contents was not kept" << std::endl;
            return 1;
        }

        // 41d: the appearance and the text survive saving and reloading.
        QTemporaryDir tempDir;
        const std::string savedPath = tempDir.filePath("freetext_outline.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        uint64_t written = 0;
        if (saveFd < 0 || !doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 41d: saveAsCopy failed" << std::endl;
            return 1;
        }
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 41d: reload failed" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        const auto freshList = freshPage ? freshPage->listAnnotations() : std::vector<pdf::AnnotationItem>{};
        if (freshList.size() != 1 || freshList[0].contents != ft.contents) {
            std::cerr << "[FAIL] Test 41d: the reloaded box or its Persian text is wrong" << std::endl;
            return 1;
        }
        if (!checkInk(freshPage->renderWholePage(1.0, 1.0), "after save and reload")) {
            return 1;
        }

        // 41e: a requested border is drawn around the box, in the text colour; without one there is no frame.
        if (lum(page->renderWholePage(1.0, 1.0), 101, 630) < 240) {
            std::cerr << "[FAIL] Test 41e: a text box that asked for no border has a frame" << std::endl;
            return 1;
        }
        page->removeAnnotationByName(QStringLiteral("freetext-41"));
        pdf::AnnotationItem framed = ft;
        framed.name = QStringLiteral("freetext-41-framed");
        framed.borderWidth = 3.0;
        if (!page->addFreeTextAnnotation(framed, 12.0)) {
            std::cerr << "[FAIL] Test 41e: adding the framed box failed" << std::endl;
            return 1;
        }
        const pdf::PixelBuffer framedRender = page->renderWholePage(1.0, 1.0);
        if (lum(framedRender, 101, 630) > 60 || lum(framedRender, 200, 658) > 60 || lum(framedRender, 200, 640 + 15) < 240) {
            std::cerr << "[FAIL] Test 41e: the 3 pt frame of the box is not drawn where expected" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: outlines are drawn (holes, curves), survive save and reload; unsupported text and hostile outlines are refused." << std::endl;
    }

    // --- Test 42: M4 vector/text Stamp lifecycle, /AP persistence, and hostile input ---
    std::cout << "Test 42: Stamp annotations, visible /AP persistence, and hostile bounds..." << std::endl;
    {
        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) { pdf::AnnotationPathElement e; e.kind = k; e.x = x; e.y = y; return e; };
        pdf::AnnotationItem stamp;
        stamp.subtype = pdf::AnnotationSubtype::Stamp;
        stamp.left = 100; stamp.bottom = 600; stamp.right = 300; stamp.top = 660;
        stamp.contents = QStringLiteral("APPROVED");
        stamp.colorArgb = 0xFF008000; stamp.hasColor = true; stamp.borderWidth = 3.0;
        stamp.flags = 4; stamp.name = QStringLiteral("stamp-42");
        stamp.textOutline = {el(Kind::MoveTo, 145, 620), el(Kind::LineTo, 175, 620),
                             el(Kind::LineTo, 175, 640), el(Kind::LineTo, 145, 640)};

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 42: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page || !page->addStampAnnotation(stamp) || page->listAnnotations().size() != 1) {
            std::cerr << "[FAIL] Test 42: valid Stamp was not created" << std::endl;
            return 1;
        }
        auto lum = [](const pdf::PixelBuffer& b, int x, int y) {
            const uint32_t px = reinterpret_cast<const uint32_t*>(b.data() + (b.height() - 1 - y) * b.stride())[x];
            return (static_cast<int>(px & 0xFF) + static_cast<int>((px >> 8) & 0xFF) + static_cast<int>((px >> 16) & 0xFF)) / 3;
        };
        auto checkStampInk = [&](const pdf::PixelBuffer& rendered, const char* when) {
            if (!rendered.isValid() || lum(rendered, 150, 630) > 180 || lum(rendered, 101, 630) > 180) {
                std::cerr << "[FAIL] Test 42: stamp vector fill/border is not visible " << when << std::endl;
                return false;
            }
            return true;
        };
        if (!checkStampInk(page->renderWholePage(1.0, 1.0), "after creation")) return 1;

        auto rejectedWithoutOrphan = [&](const pdf::AnnotationItem& bad, const char* what) {
            if (page->addStampAnnotation(bad) || page->listAnnotations().size() != 1) {
                std::cerr << "[FAIL] Test 42: accepted hostile " << what << " or left an orphan annotation" << std::endl;
                return false;
            }
            return true;
        };
        pdf::AnnotationItem bad = stamp;
        bad.contents = QString(129, QLatin1Char('X'));
        if (!rejectedWithoutOrphan(bad, "overlong stamp text")) return 1;
        bad = stamp;
        bad.textOutline.assign(pdf::kMaxStampVectorElements + 1, pdf::AnnotationPathElement{});
        for (auto& e : bad.textOutline) e.kind = Kind::MoveTo;
        if (!rejectedWithoutOrphan(bad, "oversized vector outline")) return 1;
        bad = stamp; bad.right = bad.left;
        if (!rejectedWithoutOrphan(bad, "degenerate rectangle")) return 1;
        bad = stamp; bad.right = bad.left - 1;
        if (!rejectedWithoutOrphan(bad, "inverted rectangle")) return 1;
        bad = stamp; bad.left = std::numeric_limits<double>::infinity();
        if (!rejectedWithoutOrphan(bad, "non-finite rectangle")) return 1;
        bad = stamp; bad.textOutline.clear();
        if (!rejectedWithoutOrphan(bad, "empty text outline")) return 1;
        bad = stamp; bad.contents = QStringLiteral("   ");
        if (!rejectedWithoutOrphan(bad, "whitespace-only stamp text")) return 1;

        QTemporaryDir tempDir;
        const std::string savedPath = tempDir.filePath("stamp_m4.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        uint64_t written = 0;
        if (saveFd < 0 || !doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 42: saveAsCopy failed" << std::endl;
            return 1;
        }
#ifdef _WIN32
        ::_close(saveFd);
#else
        ::close(saveFd);
#endif

        // Inspect the persisted annotation itself to ensure the PDF has a non-empty normal appearance stream.
        FPDF_DOCUMENT rawDoc = FPDF_LoadDocument(savedPath.c_str(), nullptr);
        FPDF_PAGE rawPage = rawDoc ? FPDF_LoadPage(rawDoc, 0) : nullptr;
        bool hasNormalAp = false;
        if (rawPage) {
            for (int i = 0; i < FPDFPage_GetAnnotCount(rawPage); ++i) {
                FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rawPage, i);
                if (!annot) continue;
                if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_STAMP &&
                    FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0) > sizeof(FPDF_WCHAR)) {
                    hasNormalAp = true;
                }
                FPDFPage_CloseAnnot(annot);
            }
            FPDF_ClosePage(rawPage);
        }
        if (rawDoc) FPDF_CloseDocument(rawDoc);
        if (!hasNormalAp) {
            std::cerr << "[FAIL] Test 42: saved Stamp has no normal /AP stream" << std::endl;
            return 1;
        }
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 42: saved PDF did not reload" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        const auto listed = freshPage ? freshPage->listAnnotations() : std::vector<pdf::AnnotationItem>{};
        if (listed.size() != 1 || listed[0].subtype != pdf::AnnotationSubtype::Stamp || listed[0].contents != stamp.contents ||
            !checkStampInk(freshPage->renderWholePage(1.0, 1.0), "after save/reload")) {
            std::cerr << "[FAIL] Test 42: Stamp metadata or appearance did not survive save/reload" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: vector Stamp /AP renders, persists, and hostile inputs leave no orphan annotation." << std::endl;
    }

    // --- Test 43: M4 FileAttachment lifecycle, byte-exact /FS persistence, and hostile input ---
    std::cout << "Test 43: FileAttachment annotations, payload persistence, and hostile filenames..." << std::endl;
    {
        pdf::AnnotationItem attachment;
        attachment.subtype = pdf::AnnotationSubtype::FileAttachment;
        attachment.left = 200; attachment.bottom = 600; attachment.right = 220; attachment.top = 620;
        attachment.name = QStringLiteral("file-attachment-43");
        attachment.attachmentFileName = QStringLiteral("notes.bin");
        attachment.binaryPayload = QByteArray("M4 attachment\0bytes", 19);
        attachment.flags = 4;

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(samplePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 43: loadFromFile failed" << std::endl;
            return 1;
        }
        auto page = doc->getPage(0);
        if (!page || !page->addFileAttachmentAnnotation(attachment) || page->listAnnotations().size() != 1 ||
            page->listAnnotations()[0].attachmentFileName != attachment.attachmentFileName) {
            std::cerr << "[FAIL] Test 43: valid FileAttachment was not created/listed" << std::endl;
            return 1;
        }
        auto rejectedWithoutOrphan = [&](const pdf::AnnotationItem& bad, const char* what) {
            if (page->addFileAttachmentAnnotation(bad) || page->listAnnotations().size() != 1) {
                std::cerr << "[FAIL] Test 43: accepted hostile " << what << " or left an orphan annotation" << std::endl;
                return false;
            }
            return true;
        };
        for (const QString& badName : {QStringLiteral("../test.txt"), QStringLiteral("foo/bar.bin"),
                                       QStringLiteral("foo\\bar.bin"), QString::fromLatin1("has\0nul", 7),
                                       QString(256, QLatin1Char('x')), QStringLiteral(" leading.txt"),
                                       QStringLiteral("trailing.txt "), QStringLiteral("bad\nname")}) {
            pdf::AnnotationItem bad = attachment;
            bad.attachmentFileName = badName;
            if (!rejectedWithoutOrphan(bad, "unsafe filename")) return 1;
        }
        pdf::AnnotationItem tooLarge = attachment;
        tooLarge.binaryPayload = QByteArray(pdf::kMaxAnnotationAttachmentBytes + 1, 'x');
        if (!rejectedWithoutOrphan(tooLarge, "oversized attachment payload")) return 1;
        pdf::AnnotationItem bad = attachment; bad.right = bad.left;
        if (!rejectedWithoutOrphan(bad, "degenerate attachment rectangle")) return 1;
        bad = attachment; bad.right = bad.left - 1;
        if (!rejectedWithoutOrphan(bad, "inverted attachment rectangle")) return 1;
        bad = attachment; bad.left = std::numeric_limits<double>::infinity();
        if (!rejectedWithoutOrphan(bad, "non-finite attachment rectangle")) return 1;
        bad = attachment; bad.left = 1e7; bad.right = 1e7 + 20;
        if (!rejectedWithoutOrphan(bad, "out-of-bounds attachment coordinate")) return 1;

        QTemporaryDir tempDir;
        const std::string savedPath = tempDir.filePath("attachment_m4.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        uint64_t written = 0;
        if (saveFd < 0 || !doc->saveAsCopy(saveFd, true, written, nullptr) || written == 0) {
            std::cerr << "[FAIL] Test 43: saveAsCopy failed" << std::endl;
            return 1;
        }
#ifdef _WIN32
        ::_close(saveFd);
#else
        ::close(saveFd);
#endif

        FPDF_DOCUMENT rawDoc = FPDF_LoadDocument(savedPath.c_str(), nullptr);
        FPDF_PAGE rawPage = rawDoc ? FPDF_LoadPage(rawDoc, 0) : nullptr;
        bool payloadMatches = false;
        bool foundFileSpec = false;
        if (rawPage) {
            for (int i = 0; i < FPDFPage_GetAnnotCount(rawPage); ++i) {
                FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rawPage, i);
                if (!annot) continue;
                if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_FILEATTACHMENT) {
                    const uint32_t annotFlags = FPDFAnnot_GetFlags(annot);
                    if ((annotFlags & FPDF_ANNOT_FLAG_NOVIEW) != 0 || (annotFlags & FPDF_ANNOT_FLAG_PRINT) == 0) {
                        std::cerr << "[FAIL] Test 43: attachment has NOVIEW set or PRINT missing: flags=" << annotFlags << std::endl;
                        FPDFPage_CloseAnnot(annot);
                        return 1;
                    }
                    FPDF_ATTACHMENT embedded = FPDFAnnot_GetFileAttachment(annot);
                    if (embedded) {
                        foundFileSpec = true;
                        std::vector<unsigned char> bytes(static_cast<size_t>(attachment.binaryPayload.size()));
                        unsigned long outLength = 0;
                        const bool got = FPDFAttachment_GetFile(embedded, bytes.data(),
                            static_cast<unsigned long>(bytes.size()), &outLength);
                        payloadMatches = got && outLength == bytes.size() &&
                            std::memcmp(bytes.data(), attachment.binaryPayload.constData(), bytes.size()) == 0;
                    }
                }
                FPDFPage_CloseAnnot(annot);
            }
            FPDF_ClosePage(rawPage);
        }
        if (rawDoc) FPDF_CloseDocument(rawDoc);
        if (!foundFileSpec || !payloadMatches) {
            std::cerr << "[FAIL] Test 43: saved /FS attachment did not return byte-exact payload" << std::endl;
            return 1;
        }
        auto freshDoc = pdf::createDocument();
        if (freshDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 43: saved PDF did not reload" << std::endl;
            return 1;
        }
        auto freshPage = freshDoc->getPage(0);
        const auto listed = freshPage ? freshPage->listAnnotations() : std::vector<pdf::AnnotationItem>{};
        if (listed.size() != 1 || listed[0].subtype != pdf::AnnotationSubtype::FileAttachment ||
            listed[0].attachmentFileName != attachment.attachmentFileName || !listed[0].binaryPayload.isEmpty()) {
            std::cerr << "[FAIL] Test 43: attachment metadata did not survive reload or listing read payload eagerly" << std::endl;
            return 1;
        }
        // Test that existing attachment annotations with untrusted filenames (e.g. directory separators or traversal)
        // are treated as bounded metadata during listing without failing serialization.
        pdf::AnnotationItem existingUntrusted = attachment;
        existingUntrusted.attachmentFileName = QStringLiteral("folder/sub.txt");
        if (!pdf::isValidAnnotationPayload(existingUntrusted)) {
            std::cerr << "[FAIL] Test 43: existing attachment with separator must be allowed as bounded metadata" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: /FS file bytes persist exactly, filenames are fail-closed, and listing stays metadata-only." << std::endl;
    }

    // --- TEST 44: Milestone M5 Slice 1 Read-only Form Field Enumeration ---
    std::cout << "[TEST 44] Testing interactive form field enumeration (Milestone M5 Slice 1)..." << std::endl;
    {
        // 44a: Form fields on a plain document without widgets
        auto plainDoc = pdf::createDocument();
        if (plainDoc->loadFromFile(samplePath) == pdf::DocumentError::None) {
            auto plainPage = plainDoc->getPage(0);
            if (plainPage) {
                bool truncated = false;
                auto fields = plainPage->listFormFields(&truncated);
                if (!fields.empty() || truncated) {
                    std::cerr << "[FAIL] Test 44a: Plain page must return empty form fields list without truncation" << std::endl;
                    return 1;
                }
            }
        }

        // 44b: Form field enumeration on annots_forms.pdf
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        std::string formsPath = root + "/tests/fixtures/redaction/annots_forms.pdf";
        if (!QFile::exists(QString::fromStdString(formsPath))) {
            formsPath = "tests/fixtures/redaction/annots_forms.pdf";
        }
        if (QFile::exists(QString::fromStdString(formsPath))) {
            auto formsDoc = pdf::createDocument();
            if (formsDoc->loadFromFile(formsPath) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 44b: Failed to load annots_forms.pdf" << std::endl;
                return 1;
            }
            auto formsPage = formsDoc->getPage(0);
            if (!formsPage) {
                std::cerr << "[FAIL] Test 44b: Page 0 is null in annots_forms.pdf" << std::endl;
                return 1;
            }
            bool truncated = false;
            auto fields = formsPage->listFormFields(&truncated);
            if (fields.empty()) {
                std::cerr << "[FAIL] Test 44b: Expected form fields in annots_forms.pdf, got 0" << std::endl;
                return 1;
            }
            if (truncated) {
                std::cerr << "[FAIL] Test 44b: annots_forms.pdf should not be truncated" << std::endl;
                return 1;
            }
            const auto& firstField = fields[0];
            if (!firstField.isValid() || firstField.pageIndex != 0 || firstField.controlIndex < 0) {
                std::cerr << "[FAIL] Test 44b: Invalid FormFieldItem extracted" << std::endl;
                return 1;
            }
            if (firstField.right <= firstField.left || firstField.top <= firstField.bottom) {
                std::cerr << "[FAIL] Test 44b: Invalid bounding box geometry for form field" << std::endl;
                return 1;
            }
            // Verify contains() hit testing
            const double midX = (firstField.left + firstField.right) / 2.0;
            const double midY = (firstField.bottom + firstField.top) / 2.0;
            if (!firstField.contains(midX, midY)) {
                std::cerr << "[FAIL] Test 44b: FormFieldItem::contains failed for center point" << std::endl;
                return 1;
            }
            if (firstField.contains(firstField.left - 10.0, midY)) {
                std::cerr << "[FAIL] Test 44b: FormFieldItem::contains false positive outside rect" << std::endl;
                return 1;
            }
        }

        // 44c: Budget calculation check
        pdf::FormFieldItem testBudgetField;
        testBudgetField.fieldName = QStringLiteral("testField");
        testBudgetField.value = QStringLiteral("someValue");
        testBudgetField.options = {QStringLiteral("opt1"), QStringLiteral("opt2")};
        testBudgetField.selectedIndices = {0};
        const uint64_t cost = pdf::formFieldBudgetCost(testBudgetField);
        if (cost <= 128) {
            std::cerr << "[FAIL] Test 44c: formFieldBudgetCost failed to account for field content" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Form fields enumerated cleanly with valid geometry, control indices, and budget tracking." << std::endl;
    }

    // --- TEST 45: Milestone M5 Slice 2 Form Field Mutations & Incremental Save ---
    std::cout << "[TEST 45] Testing form field mutations, validation, incremental save, and EditLog (Milestone M5 Slice 2)..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        std::string fixturePath = root + "/tests/fixtures/form_fields_test.pdf";
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "../tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            std::cerr << "[FAIL] Test 45: form_fields_test.pdf fixture not found at " << fixturePath << std::endl;
            return 1;
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 45: Failed to load form_fields_test.pdf" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 45: Failed to get page 0" << std::endl;
            return 1;
        }

        // 45a: Text field mutation and validation
        // 1. Read-only field must be rejected
        if (page->setFormFieldText(QStringLiteral("locked"), 0, QStringLiteral("HackedReadOnly"), {})) {
            std::cerr << "[FAIL] Test 45a: setFormFieldText accepted mutation on ReadOnly field 'locked'" << std::endl;
            return 1;
        }
        // 2. Non-text field must be rejected
        if (page->setFormFieldText(QStringLiteral("agree"), 0, QStringLiteral("HackedCheckbox"), {})) {
            std::cerr << "[FAIL] Test 45a: setFormFieldText accepted mutation on checkbox field 'agree'" << std::endl;
            return 1;
        }
        // 3. Valid text field mutation
        if (!page->setFormFieldText(QStringLiteral("name"), 0, QStringLiteral("Bob"), {})) {
            std::cerr << "[FAIL] Test 45a: setFormFieldText failed on valid text field 'name'" << std::endl;
            return 1;
        }
        if (!page->setFormFieldText(QStringLiteral("editable_combo"), 0, QStringLiteral("Mango"), {})) {
            std::cerr << "[FAIL] Test 45a: setFormFieldText failed on editable combo 'editable_combo'" << std::endl;
            return 1;
        }

        // 45b: Toggle form field (Checkbox & RadioButton)
        // 1. Valid checkbox toggle
        if (!page->toggleFormField(QStringLiteral("agree"), 0, true)) {
            std::cerr << "[FAIL] Test 45b: toggleFormField failed to check 'agree'" << std::endl;
            return 1;
        }
        // 2. Radio button with NoToggleToOff cannot be turned off directly
        // In fixture, rg control 0 is initially checked.
        if (page->toggleFormField(QStringLiteral("rg"), 0, false)) {
            std::cerr << "[FAIL] Test 45b: toggleFormField allowed turning off a NoToggleToOff radio button directly" << std::endl;
            return 1;
        }
        // 3. Checking sibling radio button (control 1) must succeed and uncheck control 0
        if (!page->toggleFormField(QStringLiteral("rg"), 1, true)) {
            std::cerr << "[FAIL] Test 45b: toggleFormField failed to check sibling radio button (control 1)" << std::endl;
            return 1;
        }

        // 45c: Choice form field (Combo & Listbox)
        // 1. Out-of-bounds choice index must be rejected
        if (page->setFormFieldChoice(QStringLiteral("country"), 0, {99})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice accepted out-of-bounds index 99 on 'country'" << std::endl;
            return 1;
        }
        if (page->setFormFieldChoice(QStringLiteral("country"), 0, {-1})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice accepted negative index -1 on 'country'" << std::endl;
            return 1;
        }
        // 2. MultiSelect on single-select field must be rejected
        if (page->setFormFieldChoice(QStringLiteral("country"), 0, {0, 1})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice accepted multiple indices on single-select 'country'" << std::endl;
            return 1;
        }
        // 3. Duplicate indices must be rejected
        if (page->setFormFieldChoice(QStringLiteral("langs"), 0, {1, 1})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice accepted duplicate indices on 'langs'" << std::endl;
            return 1;
        }
        // 4. Valid single choice on 'country' (index 1 = 'Iran')
        if (!page->setFormFieldChoice(QStringLiteral("country"), 0, {1})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice failed on valid index {1} for 'country'" << std::endl;
            return 1;
        }
        // 5. Valid multi-choice on 'langs' (indices 0 and 2 = English and German)
        if (!page->setFormFieldChoice(QStringLiteral("langs"), 0, {0, 2})) {
            std::cerr << "[FAIL] Test 45c: setFormFieldChoice failed on valid indices {0, 2} for 'langs'" << std::endl;
            return 1;
        }

        // 45d: Verify current in-memory values via listFormFields
        bool truncated = false;
        auto fields = page->listFormFields(&truncated);
        if (truncated || fields.size() < 6) {
            std::cerr << "[FAIL] Test 45d: listFormFields returned unexpected count " << fields.size() << std::endl;
            return 1;
        }
        for (const auto& f : fields) {
            if (f.fieldName == "name") {
                if (f.value != "Bob") {
                    std::cerr << "[FAIL] Test 45d: 'name' field expected 'Bob', got '" << f.value.toStdString() << "'" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "agree") {
                if (!f.isChecked && f.value != "Yes") {
                    std::cerr << "[FAIL] Test 45d: 'agree' field expected checked, got isChecked=" << f.isChecked
                              << " val=" << f.value.toStdString() << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "rg") {
                if (f.controlIndex == 0 && f.isChecked) {
                    std::cerr << "[FAIL] Test 45d: 'rg' control 0 should be unchecked after sibling checked" << std::endl;
                    return 1;
                }
                if (f.controlIndex == 1 && !f.isChecked) {
                    std::cerr << "[FAIL] Test 45d: 'rg' control 1 should be checked" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "country") {
                if (f.selectedIndices != std::vector<int>{1}) {
                    std::cerr << "[FAIL] Test 45d: 'country' selectedIndices mismatch" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "langs") {
                if (f.selectedIndices != std::vector<int>{0, 2}) {
                    std::cerr << "[FAIL] Test 45d: 'langs' selectedIndices mismatch" << std::endl;
                    return 1;
                }
            }
        }

        // 45e: Incremental save and verify byte-prefix preservation & reload persistence
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 45e: Failed to create temp directory" << std::endl;
            return 1;
        }
        const std::string savedPath = tempDir.filePath("form_mutations_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 45e: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t bytesWritten = 0;
        if (!doc->saveAsCopy(saveFd, true, bytesWritten, nullptr) || bytesWritten == 0) {
            std::cerr << "[FAIL] Test 45e: saveAsCopy failed" << std::endl;
#ifdef _WIN32
            ::_close(saveFd);
#else
            ::close(saveFd);
#endif
            return 1;
        }
#ifdef _WIN32
        ::_close(saveFd);
#else
        ::close(saveFd);
#endif

        // Verify exact byte-prefix preservation
        QFile origFile(QString::fromStdString(fixturePath));
        if (!origFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 45e: Failed to read original fixture" << std::endl;
            return 1;
        }
        const QByteArray origBytes = origFile.readAll();
        origFile.close();

        QFile savedFile(QString::fromStdString(savedPath));
        if (!savedFile.open(QIODevice::ReadOnly)) {
            std::cerr << "[FAIL] Test 45e: Failed to read saved file" << std::endl;
            return 1;
        }
        const QByteArray savedBytes = savedFile.readAll();
        savedFile.close();

        if (savedBytes.size() <= origBytes.size()) {
            std::cerr << "[FAIL] Test 45e: Saved file size (" << savedBytes.size()
                      << ") <= original size (" << origBytes.size() << ")" << std::endl;
            return 1;
        }
        if (!savedBytes.startsWith(origBytes)) {
            std::cerr << "[FAIL] Test 45e: Incremental save violated byte-prefix preservation!" << std::endl;
            return 1;
        }

        // Reopen saved file in fresh document and verify values survived
        auto reloadDoc = pdf::createDocument();
        if (reloadDoc->loadFromFile(savedPath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 45e: Failed to reload saved incremental document" << std::endl;
            return 1;
        }
        auto reloadPage = reloadDoc->getPage(0);
        if (!reloadPage) {
            std::cerr << "[FAIL] Test 45e: Reloaded page 0 is null" << std::endl;
            return 1;
        }
        bool reloadTruncated = false;
        auto reloadedFields = reloadPage->listFormFields(&reloadTruncated);
        if (reloadTruncated || reloadedFields.empty()) {
            std::cerr << "[FAIL] Test 45e: Failed to list fields from reloaded document" << std::endl;
            return 1;
        }
        for (const auto& f : reloadedFields) {
            if (f.fieldName == "name") {
                if (f.value != "Bob") {
                    std::cerr << "[FAIL] Test 45e: Reloaded 'name' value mismatch: expected 'Bob', got '" << f.value.toStdString() << "'" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "rg") {
                if (f.controlIndex == 0 && f.isChecked) {
                    std::cerr << "[FAIL] Test 45e: Reloaded 'rg' control 0 unexpectedly checked" << std::endl;
                    return 1;
                }
                if (f.controlIndex == 1 && !f.isChecked) {
                    std::cerr << "[FAIL] Test 45e: Reloaded 'rg' control 1 unexpectedly unchecked" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "country") {
                if (f.selectedIndices != std::vector<int>{1}) {
                    std::cerr << "[FAIL] Test 45e: Reloaded 'country' selectedIndices mismatch" << std::endl;
                    return 1;
                }
            } else if (f.fieldName == "langs") {
                if (f.selectedIndices != std::vector<int>{0, 2}) {
                    std::cerr << "[FAIL] Test 45e: Reloaded 'langs' selectedIndices mismatch" << std::endl;
                    return 1;
                }
            }
        }

        // 45f: EditLog undo/redo and dirty tracking with form fields
        pdf::EditLog log;
        if (log.isDirty() || log.canUndo() || log.canRedo()) {
            std::cerr << "[FAIL] Test 45f: Initial EditLog state incorrect" << std::endl;
            return 1;
        }

        log.recordSetFormFieldText(0, QStringLiteral("name"), 0, QStringLiteral("Alice"), QStringLiteral("Bob"), {});
        if (!log.isDirty() || !log.canUndo() || log.canRedo()) {
            std::cerr << "[FAIL] Test 45f: EditLog state after recordSetFormFieldText incorrect" << std::endl;
            return 1;
        }

        log.recordToggleFormField(0, QStringLiteral("agree"), 0, false, true);
        log.recordSetFormFieldChoice(0, QStringLiteral("country"), 0, {0}, {1});

        if (log.activeCommands().size() != 3) {
            std::cerr << "[FAIL] Test 45f: Expected 3 active commands, got " << log.activeCommands().size() << std::endl;
            return 1;
        }

        pdf::EditCommand undoCmd;
        if (!log.undo(undoCmd) || undoCmd.type != pdf::EditCommandType::SetFormFieldChoice) {
            std::cerr << "[FAIL] Test 45f: Undo SetFormFieldChoice failed" << std::endl;
            return 1;
        }
        if (!log.undo(undoCmd) || undoCmd.type != pdf::EditCommandType::ToggleFormField) {
            std::cerr << "[FAIL] Test 45f: Undo ToggleFormField failed" << std::endl;
            return 1;
        }
        if (!log.undo(undoCmd) || undoCmd.type != pdf::EditCommandType::SetFormFieldText) {
            std::cerr << "[FAIL] Test 45f: Undo SetFormFieldText failed" << std::endl;
            return 1;
        }

        if (log.isDirty() || log.canUndo() || !log.canRedo()) {
            std::cerr << "[FAIL] Test 45f: EditLog state after undoing all commands should be clean and canRedo" << std::endl;
            return 1;
        }

        pdf::EditCommand redoCmd;
        if (!log.redo(redoCmd) || redoCmd.type != pdf::EditCommandType::SetFormFieldText) {
            std::cerr << "[FAIL] Test 45f: Redo SetFormFieldText failed" << std::endl;
            return 1;
        }
        if (!log.isDirty() || !log.canUndo()) {
            std::cerr << "[FAIL] Test 45f: EditLog should be dirty after redo" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: Form mutations, worker-side validations, byte-prefix incremental save, and EditLog verified." << std::endl;
    }

    // --- TEST 46: Form field vector appearance stream synthesis (/AP) for non-Latin / Persian text ---
    std::cout << "[TEST 46] Testing form field vector appearance stream synthesis (/AP) (Milestone M5 Slice 4)..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        std::string fixturePath = root + "/tests/fixtures/form_fields_test.pdf";
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "../tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            std::cerr << "[FAIL] Test 46: form_fields_test.pdf fixture not found at " << fixturePath << std::endl;
            return 1;
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 46: Failed to load form_fields_test.pdf" << std::endl;
            return 1;
        }

        auto page = doc->getPage(0);
        if (!page) {
            std::cerr << "[FAIL] Test 46: Failed to get page 0" << std::endl;
            return 1;
        }

        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) {
            pdf::AnnotationPathElement e;
            e.kind = k; e.x = x; e.y = y;
            return e;
        };

        // 46a: Hostile vector outlines are refused upfront
        std::vector<pdf::AnnotationPathElement> hostile = {
            el(Kind::LineTo, 80.0, 710.0), // Does not start with MoveTo
            el(Kind::MoveTo, 85.0, 715.0)
        };
        const QString nonLatinText = QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85"); // "سلام"
        if (page->setFormFieldText(QStringLiteral("name"), 0, nonLatinText, hostile)) {
            std::cerr << "[FAIL] Test 46a: Malformed vector outlines accepted" << std::endl;
            return 1;
        }

        // 46b: Valid vector outlines are accepted and synthesize /AP
        std::vector<pdf::AnnotationPathElement> validOutlines = {
            el(Kind::MoveTo, 75.0, 705.0),
            el(Kind::LineTo, 100.0, 705.0),
            el(Kind::LineTo, 100.0, 720.0),
            el(Kind::LineTo, 75.0, 720.0)
        };
        if (!page->setFormFieldText(QStringLiteral("name"), 0, nonLatinText, validOutlines)) {
            std::cerr << "[FAIL] Test 46b: setFormFieldText with valid vector outlines failed" << std::endl;
            return 1;
        }

        // Verify value was updated in listFormFields
        auto fields = page->listFormFields();
        bool foundNonLatin = false;
        for (const auto& f : fields) {
            if (f.fieldName == "name" && f.value == nonLatinText) {
                foundNonLatin = true;
                break;
            }
        }
        if (!foundNonLatin) {
            std::cerr << "[FAIL] Test 46b: 'name' field value was not updated to non-Latin text" << std::endl;
            return 1;
        }

        // 46c: Incremental save preserves synthesized /AP stream and clipping
        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 46c: Failed to create temp directory" << std::endl;
            return 1;
        }
        const std::string savedPath = tempDir.filePath("form_ap_saved.pdf").toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 46c: Failed to open saveFd" << std::endl;
            return 1;
        }
        uint64_t bytesWritten = 0;
        if (!doc->saveAsCopy(saveFd, true, bytesWritten, nullptr) || bytesWritten == 0) {
            std::cerr << "[FAIL] Test 46c: saveAsCopy failed" << std::endl;
#ifdef _WIN32
            ::_close(saveFd);
#else
            ::close(saveFd);
#endif
            return 1;
        }
#ifdef _WIN32
        ::_close(saveFd);
#else
        ::close(saveFd);
#endif

        // Inspect the persisted annotation via FPDF to ensure the PDF has synthesized normal appearance stream
        FPDF_DOCUMENT rawDoc = FPDF_LoadDocument(savedPath.c_str(), nullptr);
        FPDF_PAGE rawPage = rawDoc ? FPDF_LoadPage(rawDoc, 0) : nullptr;
        bool hasNormalAp = false;
        if (rawPage) {
            for (int i = 0; i < FPDFPage_GetAnnotCount(rawPage); ++i) {
                FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rawPage, i);
                if (!annot) continue;
                if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                    unsigned long apLen = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
                    if (apLen > sizeof(FPDF_WCHAR)) {
                        std::vector<unsigned short> buf(apLen / sizeof(unsigned short) + 1, 0);
                        FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                        reinterpret_cast<FPDF_WCHAR*>(buf.data()), apLen);
                        const QString apStr = QString::fromUtf16(reinterpret_cast<const char16_t*>(buf.data()));
                        if (apStr.contains("re W n") && apStr.contains("f\nQ")) {
                            hasNormalAp = true;
                        }
                    }
                }
                FPDFPage_CloseAnnot(annot);
            }
            FPDF_ClosePage(rawPage);
        }
        if (rawDoc) FPDF_CloseDocument(rawDoc);
        if (!hasNormalAp) {
            std::cerr << "[FAIL] Test 46c: Saved file does not contain expected vector AP stream operators" << std::endl;
            return 1;
        }

        // 46d: Setting Latin text without outlines lets PDFium regenerate a text /AP
        if (!page->setFormFieldText(QStringLiteral("name"), 0, QStringLiteral("Alice"), {})) {
            std::cerr << "[FAIL] Test 46d: setFormFieldText with Latin text failed" << std::endl;
            return 1;
        }

        const std::string clearedPath = tempDir.filePath("form_ap_cleared.pdf").toStdString();
#ifdef _WIN32
        int clearFd = ::_open(clearedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int clearFd = ::open(clearedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (clearFd >= 0) {
            uint64_t clearWritten = 0;
            doc->saveAsCopy(clearFd, true, clearWritten, nullptr);
#ifdef _WIN32
            ::_close(clearFd);
#else
            ::close(clearFd);
#endif
        }
        FPDF_DOCUMENT latinDoc = FPDF_LoadDocument(clearedPath.c_str(), nullptr);
        FPDF_PAGE latinPage = latinDoc ? FPDF_LoadPage(latinDoc, 0) : nullptr;
        bool hasLatinAppearance = false;
        if (latinPage) {
            for (int i = 0; i < FPDFPage_GetAnnotCount(latinPage); ++i) {
                FPDF_ANNOTATION annot = FPDFPage_GetAnnot(latinPage, i);
                if (!annot) continue;
                if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                    const unsigned long nameLen = FPDFAnnot_GetStringValue(annot, "T", nullptr, 0);
                    std::vector<unsigned short> nameBuf(nameLen / sizeof(unsigned short) + 1, 0);
                    const unsigned long actualNameLen = FPDFAnnot_GetStringValue(
                        annot, "T", reinterpret_cast<FPDF_WCHAR*>(nameBuf.data()), nameLen);
                    const QString fieldName = actualNameLen > sizeof(FPDF_WCHAR)
                        ? QString::fromUtf16(reinterpret_cast<const char16_t*>(nameBuf.data()),
                            static_cast<qsizetype>((actualNameLen - sizeof(FPDF_WCHAR)) / sizeof(FPDF_WCHAR)))
                        : QString();
                    if (fieldName == QStringLiteral("name")) {
                        const unsigned long apLen = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
                        std::vector<unsigned short> apBuf(apLen / sizeof(unsigned short) + 1, 0);
                        const unsigned long actualApLen = FPDFAnnot_GetAP(
                            annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                            reinterpret_cast<FPDF_WCHAR*>(apBuf.data()), apLen);
                        const QString apText = actualApLen > sizeof(FPDF_WCHAR)
                            ? QString::fromUtf16(reinterpret_cast<const char16_t*>(apBuf.data()))
                            : QString();
                        hasLatinAppearance = apText.contains(QStringLiteral("Alice")) &&
                                             !apText.contains(QStringLiteral("re W n"));
                    }
                }
                FPDFPage_CloseAnnot(annot);
            }
            FPDF_ClosePage(latinPage);
        }
        if (latinDoc) FPDF_CloseDocument(latinDoc);
        if (!hasLatinAppearance) {
            std::cerr << "[FAIL] Test 46d: saved 'name' field lacks a regenerated Alice /AP or retains stale vector clipping" << std::endl;
            return 1;
        }

        // 46e: Rollback restores prior /AP stream if a mutation fails
        // First set non-Latin text with vector outlines again
        if (!page->setFormFieldText(QStringLiteral("name"), 0, nonLatinText, validOutlines)) {
            std::cerr << "[FAIL] Test 46e: setFormFieldText failed" << std::endl;
            return 1;
        }
        // Now attempt an invalid mutation (e.g. text exceeding kMaxFormFieldTextCodeUnits)
        const QString tooLongText(35000, QChar('A'));
        if (page->setFormFieldText(QStringLiteral("name"), 0, tooLongText, validOutlines)) {
            std::cerr << "[FAIL] Test 46e: setFormFieldText accepted text exceeding maximum length" << std::endl;
            return 1;
        }
        // Verify value was rolled back / kept intact
        fields = page->listFormFields();
        for (const auto& f : fields) {
            if (f.fieldName == "name") {
                if (f.value != nonLatinText) {
                    std::cerr << "[FAIL] Test 46e: 'name' value corrupted after failed mutation: got '"
                              << f.value.toStdString() << "'" << std::endl;
                    return 1;
                }
                break;
            }
        }

#ifdef PDF_WORKER_TEST_HOOKS
        // Force the appearance verification step to fail. This proves the rollback path
        // restores both the field value and the prior /AP instead of leaving partial state.
        pdf::PdfiumPage::setForceAppearanceVerificationFailureForTesting(true);
        if (page->setFormFieldText(QStringLiteral("name"), 0, QStringLiteral("RollbackProbe"), {})) {
            pdf::PdfiumPage::setForceAppearanceVerificationFailureForTesting(false);
            std::cerr << "[FAIL] Test 46e: forced appearance-verification failure was accepted" << std::endl;
            return 1;
        }
        pdf::PdfiumPage::setForceAppearanceVerificationFailureForTesting(false);

        fields = page->listFormFields();
        bool rollbackValueOk = false;
        for (const auto& f : fields) {
            if (f.fieldName == "name") {
                rollbackValueOk = (f.value == nonLatinText);
                break;
            }
        }
        if (!rollbackValueOk) {
            std::cerr << "[FAIL] Test 46e: forced verification failure did not restore the original field value" << std::endl;
            return 1;
        }

        const std::string rollbackPath = tempDir.filePath("form_ap_rollback.pdf").toStdString();
#ifdef _WIN32
        int rollbackFd = ::_open(rollbackPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int rollbackFd = ::open(rollbackPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (rollbackFd < 0) {
            std::cerr << "[FAIL] Test 46e: failed to open rollback verification PDF" << std::endl;
            return 1;
        }
        uint64_t rollbackWritten = 0;
        const bool rollbackSaved = doc->saveAsCopy(rollbackFd, true, rollbackWritten, nullptr) &&
                                   rollbackWritten > 0;
#ifdef _WIN32
        ::_close(rollbackFd);
#else
        ::close(rollbackFd);
#endif
        if (!rollbackSaved) {
            std::cerr << "[FAIL] Test 46e: failed to save rollback verification PDF" << std::endl;
            return 1;
        }

        FPDF_DOCUMENT rollbackDoc = FPDF_LoadDocument(rollbackPath.c_str(), nullptr);
        FPDF_PAGE rollbackPage = rollbackDoc ? FPDF_LoadPage(rollbackDoc, 0) : nullptr;
        bool rollbackAppearanceOk = false;
        if (rollbackPage) {
            for (int i = 0; i < FPDFPage_GetAnnotCount(rollbackPage); ++i) {
                FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rollbackPage, i);
                if (!annot) continue;
                if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                    const unsigned long nameLen = FPDFAnnot_GetStringValue(annot, "T", nullptr, 0);
                    std::vector<unsigned short> nameBuf(nameLen / sizeof(unsigned short) + 1, 0);
                    FPDFAnnot_GetStringValue(annot, "T",
                                             reinterpret_cast<FPDF_WCHAR*>(nameBuf.data()), nameLen);
                    const QString fieldName = nameLen > sizeof(FPDF_WCHAR)
                        ? QString::fromUtf16(reinterpret_cast<const char16_t*>(nameBuf.data()))
                        : QString();
                    if (fieldName == QStringLiteral("name")) {
                        const unsigned long apLen = FPDFAnnot_GetAP(
                            annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
                        std::vector<unsigned short> apBuf(apLen / sizeof(unsigned short) + 1, 0);
                        const unsigned long actualApLen = FPDFAnnot_GetAP(
                            annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                            reinterpret_cast<FPDF_WCHAR*>(apBuf.data()), apLen);
                        const QString apText = actualApLen > sizeof(FPDF_WCHAR)
                            ? QString::fromUtf16(reinterpret_cast<const char16_t*>(apBuf.data()))
                            : QString();
                        rollbackAppearanceOk = !apText.isEmpty() &&
                                               !apText.contains(QStringLiteral("RollbackProbe"));
                    }
                }
                FPDFPage_CloseAnnot(annot);
            }
            FPDF_ClosePage(rollbackPage);
        }
        if (rollbackDoc) FPDF_CloseDocument(rollbackDoc);
        if (!rollbackAppearanceOk) {
            std::cerr << "[FAIL] Test 46e: forced verification failure left a partial /AP or lost the original /AP" << std::endl;
            return 1;
        }
#else
        std::cout << "  -> 46e forced-verification rollback SKIPPED: build with -DENABLE_TEST_HOOKS=ON." << std::endl;
#endif

        std::cout << "  -> Passed: Vector AP synthesis, Latin AP regeneration, incremental persistence, and rollback verified." << std::endl;
    }

    // --- TEST 47: Milestone M5 Slice 5 Form Flattening & Non-destructive Export ---
    std::cout << "[TEST 47] Testing form flattening and non-destructive export (Milestone M5 Slice 5)..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        std::string fixturePath = root + "/tests/fixtures/form_fields_test.pdf";
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "../tests/fixtures/form_fields_test.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            std::cerr << "[FAIL] Test 47: form_fields_test.pdf fixture not found at " << fixturePath << std::endl;
            return 1;
        }

        // 47a: In-place page flattening & idempotency
        {
            auto doc = pdf::createDocument();
            if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 47a: Failed to load form_fields_test.pdf" << std::endl;
                return 1;
            }
            auto page = doc->getPage(0);
            if (!page) {
                std::cerr << "[FAIL] Test 47a: Page 0 is null" << std::endl;
                return 1;
            }
            auto fields = page->listFormFields();
            if (fields.empty()) {
                std::cerr << "[FAIL] Test 47a: Expected form fields before flattening" << std::endl;
                return 1;
            }

            // Flatten page
            pdf::FlattenResult res = page->flatten(pdf::FlattenMode::NormalDisplay);
            if (res != pdf::FlattenResult::Success) {
                std::cerr << "[FAIL] Test 47a: page->flatten returned " << static_cast<int>(res)
                          << ", expected Success" << std::endl;
                return 1;
            }

            // Verify form fields are now 0
            auto flattenedFields = page->listFormFields();
            if (!flattenedFields.empty()) {
                std::cerr << "[FAIL] Test 47a: Form fields still present after page->flatten: "
                          << flattenedFields.size() << std::endl;
                return 1;
            }

            // Calling flatten again should return NothingToDo
            pdf::FlattenResult secondRes = page->flatten(pdf::FlattenMode::NormalDisplay);
            if (secondRes != pdf::FlattenResult::NothingToDo) {
                std::cerr << "[FAIL] Test 47a: Repeated page->flatten returned " << static_cast<int>(secondRes)
                          << ", expected NothingToDo" << std::endl;
                return 1;
            }
        }

        // 47b: In-place document flattening
        {
            auto doc = pdf::createDocument();
            if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 47b: Failed to load form_fields_test.pdf" << std::endl;
                return 1;
            }
            pdf::FlattenResult res = doc->flatten(pdf::FlattenMode::NormalDisplay);
            if (res != pdf::FlattenResult::Success) {
                std::cerr << "[FAIL] Test 47b: doc->flatten returned " << static_cast<int>(res)
                          << ", expected Success" << std::endl;
                return 1;
            }

            auto page = doc->getPage(0);
            if (!page || !page->listFormFields().empty()) {
                std::cerr << "[FAIL] Test 47b: Document still has form fields after doc->flatten" << std::endl;
                return 1;
            }

            pdf::FlattenResult secondRes = doc->flatten(pdf::FlattenMode::NormalDisplay);
            if (secondRes != pdf::FlattenResult::NothingToDo) {
                std::cerr << "[FAIL] Test 47b: Repeated doc->flatten returned " << static_cast<int>(secondRes)
                          << ", expected NothingToDo" << std::endl;
                return 1;
            }
        }

        // 47c: Non-destructive export with page flattening
        {
            auto doc = pdf::createDocument();
            if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 47c: Failed to load form_fields_test.pdf" << std::endl;
                return 1;
            }
            auto page = doc->getPage(0);
            if (!page || !page->setFormFieldText(QStringLiteral("name"), 0, QStringLiteral("ExportedName"), {})) {
                std::cerr << "[FAIL] Test 47c: Failed to setFormFieldText before export" << std::endl;
                return 1;
            }

            std::vector<uint8_t> outBytes;
            if (!doc->extractPages(0, 0, outBytes, true, pdf::FlattenMode::NormalDisplay)) {
                std::cerr << "[FAIL] Test 47c: extractPages with flatten=true failed" << std::endl;
                return 1;
            }
            if (outBytes.empty()) {
                std::cerr << "[FAIL] Test 47c: extractPages produced 0 bytes" << std::endl;
                return 1;
            }

            // CRITICAL INVARIANT: The original document MUST still have interactive form fields!
            auto origFields = page->listFormFields();
            if (origFields.empty()) {
                std::cerr << "[FAIL] Test 47c: Non-destructive guarantee violated: original doc was flattened!" << std::endl;
                return 1;
            }
            bool foundOrigName = false;
            for (const auto& f : origFields) {
                if (f.fieldName == "name" && f.value == "ExportedName") {
                    foundOrigName = true;
                    break;
                }
            }
            if (!foundOrigName) {
                std::cerr << "[FAIL] Test 47c: Original document lost modified form value" << std::endl;
                return 1;
            }

            // Load exported bytes into a new document to verify it is flattened
            QTemporaryDir tempDir;
            const QString exportedPath = tempDir.filePath("flattened_export.pdf");
            QFile exportedFile(exportedPath);
            if (!exportedFile.open(QIODevice::WriteOnly) ||
                exportedFile.write(reinterpret_cast<const char*>(outBytes.data()), static_cast<qint64>(outBytes.size())) != static_cast<qint64>(outBytes.size())) {
                std::cerr << "[FAIL] Test 47c: Failed to write exported bytes to temp file" << std::endl;
                return 1;
            }
            exportedFile.close();

            auto exportedDoc = pdf::createDocument();
            if (exportedDoc->loadFromFile(exportedPath.toStdString()) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 47c: Failed to reload exported flattened PDF" << std::endl;
                return 1;
            }
            if (exportedDoc->pageCount() != 1) {
                std::cerr << "[FAIL] Test 47c: Reloaded document page count mismatch: expected 1, got "
                          << exportedDoc->pageCount() << std::endl;
                return 1;
            }

            auto exportedPage = exportedDoc->getPage(0);
            if (!exportedPage) {
                std::cerr << "[FAIL] Test 47c: Failed to get page 0 from reloaded document" << std::endl;
                return 1;
            }

            auto exportedFields = exportedPage->listFormFields();
            if (!exportedFields.empty()) {
                std::cerr << "[FAIL] Test 47c: Exported flattened document still has " << exportedFields.size()
                          << " form fields!" << std::endl;
                return 1;
            }

            // Verify the exported page renders properly
            pdf::PixelBuffer pb = exportedPage->renderWholePage(1.0, 1.0);
            if (!pb.isValid() || pb.width() <= 0 || pb.height() <= 0 || pb.data() == nullptr) {
                std::cerr << "[FAIL] Test 47c: Exported flattened page failed to render to PixelBuffer" << std::endl;
                return 1;
            }
        }

        std::cout << "  -> Passed: In-place page & doc flattening, idempotency, and non-destructive export verified." << std::endl;
    }

    // --- TEST 48: Latin text, multiline, and Persian-named field appearances survive save and flatten ---
    std::cout << "[TEST 48] Testing saved and flattened appearances for name, notes, and persian_name..." << std::endl;
    {
        std::string root = samplePath;
        const auto slash = root.find_last_of("/\\");
        root = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
        std::string fixturePath = root + "/tests/fixtures/forms_identity_and_topology.pdf";
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "tests/fixtures/forms_identity_and_topology.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            fixturePath = "../tests/fixtures/forms_identity_and_topology.pdf";
        }
        if (!QFile::exists(QString::fromStdString(fixturePath))) {
            std::cerr << "[FAIL] Test 48: forms_identity_and_topology.pdf fixture not found" << std::endl;
            return 1;
        }

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(fixturePath) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 48: failed to load appearance fixture" << std::endl;
            return 1;
        }
        auto namePage = doc->getPage(0);
        auto notesPage = doc->getPage(1);
        if (!namePage || !notesPage ||
            !namePage->setFormFieldText(QStringLiteral("form1.name"), 0, QStringLiteral("EngineAppearanceName"), {}) ||
            !notesPage->setFormFieldText(QStringLiteral("notes"), 0,
                                         QStringLiteral("Engine first line\rEngine second line"), {})) {
            std::cerr << "[FAIL] Test 48: failed to update name or multiline notes field" << std::endl;
            return 1;
        }

        using Kind = pdf::AnnotationPathElement::Kind;
        auto el = [](Kind k, double x, double y) {
            pdf::AnnotationPathElement e;
            e.kind = k;
            e.x = x;
            e.y = y;
            return e;
        };
        const std::vector<pdf::AnnotationPathElement> persianOutlines = {
            el(Kind::MoveTo, 80.0, 486.0),
            el(Kind::LineTo, 88.0, 486.0),
            el(Kind::LineTo, 88.0, 498.0),
            el(Kind::LineTo, 80.0, 498.0)
        };
        const QString persianText = QString::fromUtf8("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85");
        if (!namePage->setFormFieldText(QStringLiteral("persian_name"), 0, persianText, persianOutlines)) {
            std::cerr << "[FAIL] Test 48: failed to update persian_name with vector appearance" << std::endl;
            return 1;
        }

        bool nameValueOk = false;
        bool persianValueOk = false;
        for (const auto& field : namePage->listFormFields()) {
            if (field.fieldName == "form1.name" && field.value == QStringLiteral("EngineAppearanceName")) nameValueOk = true;
            if (field.fieldName == "persian_name" && field.value == persianText) persianValueOk = true;
        }
        bool notesValueOk = false;
        for (const auto& field : notesPage->listFormFields()) {
            QString normalizedValue = field.value;
            normalizedValue.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
            normalizedValue.replace(QLatin1Char('\r'), QLatin1Char('\n'));
            if (field.fieldName == "notes" &&
                normalizedValue == QStringLiteral("Engine first line\nEngine second line")) {
                notesValueOk = true;
            }
        }
        if (!nameValueOk || !notesValueOk || !persianValueOk) {
            std::cerr << "[FAIL] Test 48: field values did not survive engine readback" << std::endl;
            return 1;
        }

        QTemporaryDir tempDir;
        if (!tempDir.isValid()) {
            std::cerr << "[FAIL] Test 48: failed to create temporary directory" << std::endl;
            return 1;
        }
        const std::string savedPath = tempDir.filePath(QStringLiteral("appearances_saved.pdf")).toStdString();
#ifdef _WIN32
        int saveFd = ::_open(savedPath.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
        int saveFd = ::open(savedPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
#endif
        if (saveFd < 0) {
            std::cerr << "[FAIL] Test 48: failed to open save output" << std::endl;
            return 1;
        }
        uint64_t bytesWritten = 0;
        const bool saved = doc->saveAsCopy(saveFd, true, bytesWritten, nullptr) && bytesWritten > 0;
#ifdef _WIN32
        ::_close(saveFd);
#else
        ::close(saveFd);
#endif
        if (!saved) {
            std::cerr << "[FAIL] Test 48: incremental save failed" << std::endl;
            return 1;
        }

        FPDF_DOCUMENT rawDoc = FPDF_LoadDocument(savedPath.c_str(), nullptr);
        auto savedAppearance = [&](int pageIndex, const QString& fieldName) {
            FPDF_PAGE rawPage = rawDoc ? FPDF_LoadPage(rawDoc, pageIndex) : nullptr;
            QString appearance;
            if (rawPage) {
                for (int i = 0; i < FPDFPage_GetAnnotCount(rawPage); ++i) {
                    FPDF_ANNOTATION annot = FPDFPage_GetAnnot(rawPage, i);
                    if (!annot) continue;
                    if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_WIDGET) {
                        const unsigned long nameLen = FPDFAnnot_GetStringValue(annot, "T", nullptr, 0);
                        std::vector<unsigned short> nameBuf(nameLen / sizeof(unsigned short) + 1, 0);
                        const unsigned long actualNameLen = FPDFAnnot_GetStringValue(
                            annot, "T", reinterpret_cast<FPDF_WCHAR*>(nameBuf.data()), nameLen);
                        const QString widgetName = actualNameLen > sizeof(FPDF_WCHAR)
                            ? QString::fromUtf16(reinterpret_cast<const char16_t*>(nameBuf.data()),
                                static_cast<qsizetype>((actualNameLen - sizeof(FPDF_WCHAR)) / sizeof(FPDF_WCHAR)))
                            : QString();
                        if (widgetName == fieldName) {
                            const unsigned long apLen = FPDFAnnot_GetAP(annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, nullptr, 0);
                            std::vector<unsigned short> apBuf(apLen / sizeof(unsigned short) + 1, 0);
                            const unsigned long actualApLen = FPDFAnnot_GetAP(
                                annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                reinterpret_cast<FPDF_WCHAR*>(apBuf.data()), apLen);
                            if (actualApLen > sizeof(FPDF_WCHAR)) {
                                appearance = QString::fromUtf16(reinterpret_cast<const char16_t*>(apBuf.data()));
                            }
                        }
                    }
                    FPDFPage_CloseAnnot(annot);
                }
                FPDF_ClosePage(rawPage);
            }
            return appearance;
        };
        const QString nameAppearance = savedAppearance(0, QStringLiteral("name"));
        const QString notesAppearance = savedAppearance(1, QStringLiteral("notes"));
        const QString persianAppearance = savedAppearance(0, QStringLiteral("persian_name"));
        if (rawDoc) FPDF_CloseDocument(rawDoc);
        if (!nameAppearance.contains(QStringLiteral("EngineAppearanceName")) ||
            !notesAppearance.contains(QStringLiteral("Engine first line")) ||
            !notesAppearance.contains(QStringLiteral("Engine second line")) ||
            !persianAppearance.contains(QStringLiteral("re W n")) ||
            !persianAppearance.contains(QStringLiteral("f\nQ"))) {
            std::cerr << "[FAIL] Test 48: saved /AP is missing name/notes text or persian_name vector ink" << std::endl;
            return 1;
        }

        std::vector<uint8_t> flatBytes;
        if (!doc->extractPages(0, 2, flatBytes, true, pdf::FlattenMode::NormalDisplay) || flatBytes.empty()) {
            std::cerr << "[FAIL] Test 48: failed to flatten all appearance fixture pages" << std::endl;
            return 1;
        }
        const QString flatPath = tempDir.filePath(QStringLiteral("appearances_flattened.pdf"));
        QFile flatFile(flatPath);
        if (!flatFile.open(QIODevice::WriteOnly) ||
            flatFile.write(reinterpret_cast<const char*>(flatBytes.data()), static_cast<qint64>(flatBytes.size())) !=
                static_cast<qint64>(flatBytes.size())) {
            std::cerr << "[FAIL] Test 48: failed to write flattened output" << std::endl;
            return 1;
        }
        flatFile.close();

        auto flatDoc = pdf::createDocument();
        if (flatDoc->loadFromFile(flatPath.toStdString()) != pdf::DocumentError::None) {
            std::cerr << "[FAIL] Test 48: failed to reload flattened output" << std::endl;
            return 1;
        }
        const auto flatNameText = flatDoc->getPage(0)->extractText().text;
        const auto flatNotesText = flatDoc->getPage(1)->extractText().text;
        const QString flatName = QString::fromStdU16String(flatNameText);
        const QString flatNotes = QString::fromStdU16String(flatNotesText);
        if (!flatName.contains(QStringLiteral("EngineAppearanceName")) ||
            !flatNotes.contains(QStringLiteral("Engine first line")) ||
            !flatNotes.contains(QStringLiteral("Engine second line"))) {
            std::cerr << "[FAIL] Test 48: flattened text extraction omitted name or multiline notes" << std::endl;
            return 1;
        }

        const pdf::PixelBuffer flatPersianPage = flatDoc->getPage(0)->renderWholePage(1.0, 1.0);
        int persianInk = 0;
        for (int y = 288; flatPersianPage.isValid() && y < 312; ++y) {
            const uint8_t* row = flatPersianPage.data() + static_cast<size_t>(y) * flatPersianPage.stride();
            for (int x = 72; x < 300; ++x) {
                const uint8_t* pixel = row + static_cast<size_t>(x) * 4;
                if (pixel[0] < 235 || pixel[1] < 235 || pixel[2] < 235) ++persianInk;
            }
        }
        if (!flatPersianPage.isValid() || persianInk == 0) {
            std::cerr << "[FAIL] Test 48: flattened persian_name rectangle contains no rendered ink" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: Saved AP text, flattened extraction, and persian_name rectangle ink verified." << std::endl;
    }

    // --- TEST 49: Page Organization (T44) - subset, reorder, relative rotation, dangling counts, live-doc immutability ---
    std::cout << "[TEST 49] Testing PdfiumDocument::organizePages subset, reorder, rotation, and live-doc immutability..." << std::endl;
    {
        const QDir rootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        const std::string richPath = rootDir.filePath(QStringLiteral("tests/fixtures/page_org_rich.pdf")).toStdString();
        auto doc = pdf::createDocument();
        if (doc->loadFromFile(richPath) != pdf::DocumentError::None || doc->pageCount() != 4) {
            std::cerr << "[FAIL] Test 49: failed to load page_org_rich.pdf" << std::endl;
            return 1;
        }

        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;
        const QString out1 = tdir.filePath(QStringLiteral("org1.pdf"));
        QFile f1(out1);
        if (!f1.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;

        const auto t0 = std::chrono::steady_clock::now();
        const auto res1 = doc->organizePages({{3, 90}, {1, 180}, {0, 270}}, f1.handle());
        const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count();
        f1.close();

        if (res1.status != pdf::OrganizeStatus::Ok || res1.bytesWritten == 0) {
            std::cerr << "[FAIL] Test 49: organizePages failed with status=" << static_cast<int>(res1.status) << std::endl;
            return 1;
        }
        // Page index 2 was deleted: Bookmark 3 and Link 2 on page 0 both targeted index 2.
        if (res1.danglingOutlineCount != 1 || res1.danglingLinkCount != 1) {
            std::cerr << "[FAIL] Test 49: expected danglingOutlineCount=1, danglingLinkCount=1, got "
                      << res1.danglingOutlineCount << ", " << res1.danglingLinkCount << std::endl;
            return 1;
        }
        std::cout << "  -> organizePages (with link scan) completed in " << elapsedUs << " us" << std::endl;

        // Live document must remain completely unchanged.
        if (doc->pageCount() != 4 ||
            std::abs(doc->pageSizePoints(0).first - 400.0) > 1.0 ||
            !QString::fromStdU16String(doc->getPage(0)->extractText().text).contains(QStringLiteral("PAGE 1"))) {
            std::cerr << "[FAIL] Test 49: live document was mutated by organizePages" << std::endl;
            return 1;
        }

        // Reload and verify organized output: sizes, text markers, and rotations.
        auto outDoc = pdf::createDocument();
        if (outDoc->loadFromFile(out1.toStdString()) != pdf::DocumentError::None || outDoc->pageCount() != 3) {
            std::cerr << "[FAIL] Test 49: failed to reload org1.pdf or wrong pageCount" << std::endl;
            return 1;
        }
        const struct { double w; double h; const char* marker; int rot; } expected[3] = {
            {500.0, 700.0, "PAGE 4", 90},   // 700x500 rotated 90 deg -> 500x700 in pageSizePoints
            {500.0, 700.0, "PAGE 2", 180},
            {600.0, 400.0, "PAGE 1", 270},  // 400x600 rotated 270 deg -> 600x400 in pageSizePoints
        };
        for (int i = 0; i < 3; ++i) {
            const auto sz = outDoc->pageSizePoints(i);
            const QString txt = QString::fromStdU16String(outDoc->getPage(i)->extractText().text);
            if (std::abs(sz.first - expected[i].w) > 1.0 || std::abs(sz.second - expected[i].h) > 1.0 ||
                !txt.contains(QString::fromLatin1(expected[i].marker))) {
                std::cerr << "[FAIL] Test 49: page " << i << " mismatch: size=(" << sz.first << "," << sz.second
                          << ") text=" << txt.toStdString() << std::endl;
                return 1;
            }
        }

        // Relative rotation check: rotate page 0 (already 90) by another 90 -> 180 (back to 700x500).
        const QString out2 = tdir.filePath(QStringLiteral("org2.pdf"));
        QFile f2(out2);
        if (!f2.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
        const auto res2 = outDoc->organizePages({{0, 90}}, f2.handle());
        f2.close();
        auto outDoc2 = pdf::createDocument();
        if (res2.status != pdf::OrganizeStatus::Ok ||
            outDoc2->loadFromFile(out2.toStdString()) != pdf::DocumentError::None ||
            std::abs(outDoc2->pageSizePoints(0).first - 700.0) > 1.0 ||
            std::abs(outDoc2->pageSizePoints(0).second - 500.0) > 1.0) {
            std::cerr << "[FAIL] Test 49: relative rotation did not add to existing page rotation" << std::endl;
            return 1;
        }
        std::cout << "  -> Passed: subset, reorder, relative rotation, dangling counts, and live-doc immutability verified." << std::endl;
    }

    // --- TEST 50: Page Organization (T44) - permission, signature, encryption, and streamed-source guards ---
    std::cout << "[TEST 50] Testing PdfiumDocument::organizePages permission, signature, encryption, and streamed guards..." << std::endl;
    {
        const QDir rootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;

        auto checkZeroBytes = [&](const QString& p) -> bool {
            return QFileInfo(p).size() == 0;
        };

        // 1. R3+ assemble denied
        {
            auto d = pdf::createDocument();
            const std::string p = rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r3_denied.pdf")).toStdString();
            if (d->loadFromFile(p, "userpw") != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 50: failed to load r3_denied" << std::endl;
                return 1;
            }
            const QString out = tdir.filePath(QStringLiteral("r3_denied_out.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowDecrypt = true;
            const auto res = d->organizePages({{0, 0}}, f.handle(), opts);
            f.close();
            if (res.status != pdf::OrganizeStatus::PermissionDenied || !checkZeroBytes(out) || d->pageCount() != 4) {
                std::cerr << "[FAIL] Test 50: R3+ assemble denied did not return PermissionDenied with 0 bytes" << std::endl;
                return 1;
            }
        }

        // 2. R2 modify denied
        {
            auto d = pdf::createDocument();
            const std::string p = rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r2_denied.pdf")).toStdString();
            if (d->loadFromFile(p, "userpw") != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 50: failed to load r2_denied" << std::endl;
                return 1;
            }
            const QString out = tdir.filePath(QStringLiteral("r2_denied_out.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowDecrypt = true;
            const auto res = d->organizePages({{0, 0}}, f.handle(), opts);
            f.close();
            if (res.status != pdf::OrganizeStatus::PermissionDenied || !checkZeroBytes(out)) {
                std::cerr << "[FAIL] Test 50: R2 modify denied did not return PermissionDenied with 0 bytes" << std::endl;
                return 1;
            }
        }

        // 3. R4+ assemble allowed (with other restrictions): EncryptedNotAcknowledged then Ok with allowDecrypt -> reloads without password
        {
            auto d = pdf::createDocument();
            const std::string p = rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r4_allowed.pdf")).toStdString();
            if (d->loadFromFile(p, "userpw") != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 50: failed to load r4_allowed" << std::endl;
                return 1;
            }
            if (d->getOutline().empty()) {
                std::cerr << "[FAIL] Test 50: control assertion failed — r4_allowed source has no outline" << std::endl;
                return 1;
            }
            const QString out1 = tdir.filePath(QStringLiteral("r4_noack.pdf"));
            QFile f1(out1);
            if (!f1.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res1 = d->organizePages({{0, 0}}, f1.handle(), {});
            f1.close();
            if (res1.status != pdf::OrganizeStatus::EncryptedNotAcknowledged || !checkZeroBytes(out1)) {
                std::cerr << "[FAIL] Test 50: expected EncryptedNotAcknowledged" << std::endl;
                return 1;
            }

            const QString out2 = tdir.filePath(QStringLiteral("r4_ack.pdf"));
            QFile f2(out2);
            if (!f2.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowDecrypt = true;
            const auto res2 = d->organizePages({{0, 0}}, f2.handle(), opts);
            f2.close();
            auto reloaded = pdf::createDocument();
            const auto reloadErr = reloaded->loadFromFile(out2.toStdString());
            if (res2.status != pdf::OrganizeStatus::Ok ||
                reloadErr != pdf::DocumentError::None ||
                reloaded->pageCount() != 1 ||
                !reloaded->getOutline().empty()) {
                std::cerr << "[FAIL] Test 50: allowDecrypt output failed, still requires password, or unexpectedly kept outlines (status="
                          << static_cast<int>(res2.status) << " reloadErr=" << static_cast<int>(reloadErr)
                          << " pages=" << reloaded->pageCount()
                          << " outlines=" << reloaded->getOutline().size() << ")" << std::endl;
                return 1;
            }
        }

        // 4. Signed document: SignedNotAcknowledged then Ok with allowInvalidateSignatures
        {
            auto d = pdf::createDocument();
            const std::string p = rootDir.filePath(QStringLiteral("tests/fixtures/redaction/signed.pdf")).toStdString();
            if (d->loadFromFile(p) != pdf::DocumentError::None) return 1;
            const QString out1 = tdir.filePath(QStringLiteral("sig_noack.pdf"));
            QFile f1(out1);
            if (!f1.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res1 = d->organizePages({{0, 0}}, f1.handle(), {});
            f1.close();
            if (res1.status != pdf::OrganizeStatus::SignedNotAcknowledged || !checkZeroBytes(out1)) {
                std::cerr << "[FAIL] Test 50: expected SignedNotAcknowledged" << std::endl;
                return 1;
            }

            const QString out2 = tdir.filePath(QStringLiteral("sig_ack.pdf"));
            QFile f2(out2);
            if (!f2.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowInvalidateSignatures = true;
            const auto res2 = d->organizePages({{0, 90}}, f2.handle(), opts);
            f2.close();
            if (res2.status != pdf::OrganizeStatus::Ok || res2.bytesWritten == 0) {
                std::cerr << "[FAIL] Test 50: allowInvalidateSignatures failed" << std::endl;
                return 1;
            }
        }

        // 5. Streamed source (> threshold) -> StreamedSourceUnsupported
        {
            pdf::PdfiumDocument::setDescriptorStreamThresholdForTesting(64);
            QFile srcF(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_rich.pdf")));
            if (!srcF.open(QIODevice::ReadOnly)) return 1;
            auto d = pdf::createDocument();
            const auto loadErr = d->loadFromDescriptor(srcF.handle(), "", false);
            srcF.close();
            pdf::PdfiumDocument::resetDescriptorStreamThresholdForTesting();
            if (loadErr != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 50: failed to load streamed descriptor" << std::endl;
                return 1;
            }
            const QString out = tdir.filePath(QStringLiteral("streamed_out.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = d->organizePages({{0, 0}}, f.handle(), {});
            f.close();
            if (res.status != pdf::OrganizeStatus::StreamedSourceUnsupported || !checkZeroBytes(out)) {
                std::cerr << "[FAIL] Test 50: expected StreamedSourceUnsupported" << std::endl;
                return 1;
            }
        }
        std::cout << "  -> Passed: permission, signature, encryption, and streamed-source guards verified." << std::endl;
    }

    // --- TEST 51: Page Organization (T44) - invalid specs and hostile fixtures ---
    std::cout << "[TEST 51] Testing PdfiumDocument::organizePages invalid specs and hostile fixtures..." << std::endl;
    {
        const QDir rootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;

        auto doc = pdf::createDocument();
        if (doc->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_rich.pdf")).toStdString()) != pdf::DocumentError::None) {
            return 1;
        }
        const std::vector<std::vector<pdf::PageSpec>> badSpecs = {
            {},                                  // empty
            {{0, 0}, {0, 90}},                   // duplicate
            {{-1, 0}},                           // negative
            {{4, 0}},                            // out of range
            {{0, 45}},                           // bad rotation
            {{0, -90}},                          // bad rotation
            {{0, 360}},                          // bad rotation
        };
        for (size_t i = 0; i < badSpecs.size(); ++i) {
            const QString out = tdir.filePath(QStringLiteral("bad_%1.pdf").arg(i));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = doc->organizePages(badSpecs[i], f.handle());
            f.close();
            if (res.status != pdf::OrganizeStatus::InvalidSpec || QFileInfo(out).size() != 0) {
                std::cerr << "[FAIL] Test 51: bad spec " << i << " did not return InvalidSpec with 0 bytes" << std::endl;
                return 1;
            }
        }
        // Over the 10,000 cap on a >10,000-page document (kills off-by-one on kMaxOrganizedPages)
        {
            std::string bigPdf = "%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n2 0 obj\n<< /Type /Pages /Kids [";
            constexpr int kPages = 10001;
            std::vector<size_t> offs(static_cast<size_t>(kPages + 3), 0);
            for (int p = 0; p < kPages; ++p) {
                if (p > 0) bigPdf += ' ';
                bigPdf += std::to_string(p + 3) + " 0 R";
            }
            bigPdf += "] /Count " + std::to_string(kPages) + " >>\nendobj\n";
            // Fix offsets for obj 1 and 2
            offs[1] = 9;
            offs[2] = bigPdf.find("2 0 obj");
            for (int p = 0; p < kPages; ++p) {
                offs[static_cast<size_t>(p + 3)] = bigPdf.size();
                bigPdf += std::to_string(p + 3) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>\nendobj\n";
            }
            const size_t xrefPos = bigPdf.size();
            bigPdf += "xref\n0 " + std::to_string(kPages + 3) + "\n0000000000 65535 f \n";
            for (int i = 1; i <= kPages + 2; ++i) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offs[static_cast<size_t>(i)]);
                bigPdf += buf;
            }
            bigPdf += "trailer\n<< /Size " + std::to_string(kPages + 3) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";

            auto bigDoc = pdf::createDocument();
            if (bigDoc->loadFromMemory(bigPdf.data(), bigPdf.size()) != pdf::DocumentError::None ||
                bigDoc->pageCount() != kPages) {
                std::cerr << "[FAIL] Test 51: failed to load 10,001-page PDF" << std::endl;
                return 1;
            }
            std::vector<pdf::PageSpec> overCap;
            overCap.reserve(kPages);
            for (int p = 0; p < kPages; ++p) overCap.push_back({p, 0});
            const QString out = tdir.filePath(QStringLiteral("overcap.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = bigDoc->organizePages(overCap, f.handle());
            f.close();
            if (res.status != pdf::OrganizeStatus::InvalidSpec || QFileInfo(out).size() != 0) {
                std::cerr << "[FAIL] Test 51: over-cap spec did not return InvalidSpec" << std::endl;
                return 1;
            }
        }
        // Bad fd
        if (doc->organizePages({{0, 0}}, -1).status != pdf::OrganizeStatus::InvalidSpec) {
            std::cerr << "[FAIL] Test 51: writeFd=-1 did not return InvalidSpec" << std::endl;
            return 1;
        }

        // Hostile fixtures: no crash or hang
        const char* hostileNames[] = {
            "tests/fixtures/redaction/pagetree_loop.pdf",
            "tests/fixtures/redaction/lying_length.pdf",
            "tests/fixtures/redaction/form_recursion.pdf",
            "tests/fixtures/redaction/huge_page.pdf",
        };
        for (const char* name : hostileNames) {
            auto hd = pdf::createDocument();
            if (hd->loadFromFile(rootDir.filePath(QString::fromLatin1(name)).toStdString()) == pdf::DocumentError::None &&
                hd->pageCount() > 0) {
                const QString out = tdir.filePath(QStringLiteral("hostile_%1.pdf").arg(QFileInfo(QString::fromLatin1(name)).baseName()));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = hd->organizePages({{0, 0}}, f.handle());
                f.close();
                const bool validStatus =
                    (res.status == pdf::OrganizeStatus::Ok && res.bytesWritten > 0 && QFileInfo(out).size() > 0) ||
                    (res.status != pdf::OrganizeStatus::Ok && res.bytesWritten == 0 && QFileInfo(out).size() == 0);
                if (!validStatus) {
                    std::cerr << "[FAIL] Test 51: hostile fixture " << name << " returned inconsistent status="
                              << static_cast<int>(res.status) << " bytes=" << res.bytesWritten
                              << " fileSize=" << QFileInfo(out).size() << std::endl;
                    return 1;
                }
            }
        }
        std::cout << "  -> Passed: invalid specs and hostile fixtures handled cleanly." << std::endl;
    }

    // --- TEST 52: Cross-Document Page Organization (T49) - merge, insert, reorder, rotation, heartbeats, output paths ---
    std::cout << "[TEST 52] Testing PdfiumDocument::organizePages cross-document merge and insert..." << std::endl;
    {
        const QDir rootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;

        auto loadBytes = [](const QString& path) -> std::shared_ptr<const std::vector<uint8_t>> {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return nullptr;
            const QByteArray raw = f.readAll();
            return std::make_shared<std::vector<uint8_t>>(
                reinterpret_cast<const uint8_t*>(raw.constData()),
                reinterpret_cast<const uint8_t*>(raw.constData()) + raw.size());
        };

        auto buildMinimalPagesPdf = [](int kPages, const char* textPrefix = nullptr) -> std::shared_ptr<const std::vector<uint8_t>> {
            std::string out = "%PDF-1.4\n";
            std::vector<size_t> offs(static_cast<size_t>(kPages + 4), 0);
            const int fontObj = 3;
            const int firstPageObj = textPrefix ? 4 : 3;
            const int stride = textPrefix ? 2 : 1;
            const int totalObjs = (firstPageObj - 1) + kPages * stride;
            offs.assign(static_cast<size_t>(totalObjs + 1), 0);

            offs[1] = out.size();
            out += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
            offs[2] = out.size();
            out += "2 0 obj\n<< /Type /Pages /Kids [";
            for (int p = 0; p < kPages; ++p) {
                if (p > 0) out += ' ';
                out += std::to_string(firstPageObj + p * stride) + " 0 R";
            }
            out += "] /Count " + std::to_string(kPages) + " >>\nendobj\n";
            if (textPrefix) {
                offs[static_cast<size_t>(fontObj)] = out.size();
                out += "3 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n";
            }
            for (int p = 0; p < kPages; ++p) {
                const int pgObj = firstPageObj + p * stride;
                offs[static_cast<size_t>(pgObj)] = out.size();
                if (textPrefix) {
                    const int cObj = pgObj + 1;
                    out += std::to_string(pgObj) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 220 330] "
                           "/Resources << /Font << /F1 3 0 R >> >> /Contents " + std::to_string(cObj) + " 0 R >>\nendobj\n";
                    const std::string st = std::string("BT /F1 12 Tf 20 280 Td (") + textPrefix + "-" + std::to_string(p + 1) + ") Tj ET";
                    offs[static_cast<size_t>(cObj)] = out.size();
                    out += std::to_string(cObj) + " 0 obj\n<< /Length " + std::to_string(st.size()) +
                           " >>\nstream\n" + st + "\nendstream\nendobj\n";
                } else {
                    out += std::to_string(pgObj) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 140] >>\nendobj\n";
                }
            }
            const size_t xrefPos = out.size();
            out += "xref\n0 " + std::to_string(totalObjs + 1) + "\n0000000000 65535 f \n";
            for (int i = 1; i <= totalObjs; ++i) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offs[static_cast<size_t>(i)]);
                out += buf;
            }
            out += "trailer\n<< /Size " + std::to_string(totalObjs + 1) + " /Root 1 0 R >>\nstartxref\n" +
                   std::to_string(xrefPos) + "\n%%EOF\n";
            return std::make_shared<std::vector<uint8_t>>(out.begin(), out.end());
        };

        struct PageExpectation { double w; double h; const char* marker; };
        auto verifyReloadedPages = [](const QString& pdfPath, const std::vector<PageExpectation>& expected,
                                      std::unique_ptr<pdf::IDocument>* outLoaded = nullptr) -> bool {
            auto reloaded = pdf::createDocument();
            if (reloaded->loadFromFile(pdfPath.toStdString()) != pdf::DocumentError::None ||
                reloaded->pageCount() != static_cast<int>(expected.size())) {
                std::cerr << "[FAIL] Test 52: failed to reload " << pdfPath.toStdString()
                          << " or pageCount mismatch (" << reloaded->pageCount()
                          << " vs " << expected.size() << ")" << std::endl;
                return false;
            }
            for (size_t i = 0; i < expected.size(); ++i) {
                const auto sz = reloaded->pageSizePoints(static_cast<int>(i));
                const QString txt = QString::fromStdU16String(reloaded->getPage(static_cast<int>(i))->extractText().text);
                if (std::abs(sz.first - expected[i].w) > 1.0 || std::abs(sz.second - expected[i].h) > 1.0 ||
                    !txt.contains(QString::fromLatin1(expected[i].marker))) {
                    std::cerr << "[FAIL] Test 52: " << pdfPath.toStdString() << " page " << i
                              << " mismatch: got size=(" << sz.first << "," << sz.second << ") text=\""
                              << txt.toStdString() << "\", expected size=(" << expected[i].w << ","
                              << expected[i].h << ") marker=" << expected[i].marker << std::endl;
                    return false;
                }
            }
            if (outLoaded) *outLoaded = std::move(reloaded);
            return true;
        };

        auto docA = pdf::createDocument();
        if (docA->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_a.pdf")).toStdString()) != pdf::DocumentError::None ||
            docA->pageCount() != 3) {
            std::cerr << "[FAIL] Test 52: failed to load page_org_merge_a.pdf" << std::endl;
            return 1;
        }
        auto bufB = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_b.pdf")));
        auto bufC = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_c.pdf")));
        auto bufMeta = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_meta.pdf")));
        auto bufWidgets = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_widgets.pdf")));
        if (!bufB || !bufC || !bufMeta || !bufWidgets) {
            std::cerr << "[FAIL] Test 52: failed to load merge fixture bytes" << std::endl;
            return 1;
        }

        // 1. Insert at start: [B-1, B-2, A-1, A-2, A-3], PrimaryScratch preserves A's 3 outlines & link.
        {
            const QString out = tdir.filePath(QStringLiteral("insert_start.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages(
                {{0, 0, 1}, {1, 0, 1}, {0, 0, 0}, {1, 0, 0}, {2, 0, 0}},
                f.handle(), {}, nullptr, {bufB});
            f.close();
            std::unique_ptr<pdf::IDocument> reloaded;
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
                !res.secondaryCatalogDropped || res.catalogEntriesDropped ||
                res.danglingOutlineCount != 0 || res.danglingLinkCount != 0 ||
                !verifyReloadedPages(out, {
                    {380, 540, "B-1"}, {410, 560, "B-2"}, {320, 440, "A-1"}, {340, 480, "A-2"}, {360, 520, "A-3"}
                }, &reloaded)) {
                std::cerr << "[FAIL] Test 52: insert_start failed" << std::endl;
                return 1;
            }
            if (reloaded->getOutline().size() != 3) {
                std::cerr << "[FAIL] Test 52: insert_start lost primary outlines (got "
                          << reloaded->getOutline().size() << ")" << std::endl;
                return 1;
            }
        }

        // 2. Insert in middle with plain secondary C: [A-1, C-1, C-2, A-2, A-3], secondaryCatalogDropped == false.
        {
            const QString out = tdir.filePath(QStringLiteral("insert_middle.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages(
                {{0, 0, 0}, {0, 0, 1}, {1, 0, 1}, {1, 0, 0}, {2, 0, 0}},
                f.handle(), {}, nullptr, {bufC});
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
                res.secondaryCatalogDropped || res.catalogEntriesDropped ||
                !verifyReloadedPages(out, {
                    {320, 440, "A-1"}, {450, 620, "C-1"}, {470, 640, "C-2"}, {340, 480, "A-2"}, {360, 520, "A-3"}
                })) {
                std::cerr << "[FAIL] Test 52: insert_middle failed (secondaryCatalogDropped="
                          << res.secondaryCatalogDropped << ")" << std::endl;
                return 1;
            }
        }

        // 3. Insert out-of-order secondary run at end: [A-1, A-2, B-3, B-1] (deletes A-3 -> dangling=1,1).
        {
            const QString out = tdir.filePath(QStringLiteral("insert_end_reverse_run.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages(
                {{0, 0, 0}, {1, 0, 0}, {2, 0, 1}, {0, 0, 1}},
                f.handle(), {}, nullptr, {bufB});
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
                !res.secondaryCatalogDropped ||
                res.danglingOutlineCount != 1 || res.danglingLinkCount != 1 ||
                !verifyReloadedPages(out, {
                    {320, 440, "A-1"}, {340, 480, "A-2"}, {430, 580, "B-3"}, {380, 540, "B-1"}
                })) {
                std::cerr << "[FAIL] Test 52: insert_end_reverse_run failed" << std::endl;
                return 1;
            }
        }

        // 4. Three-document mixed reorder + rotations + heartbeat verification.
        {
            const QString out = tdir.filePath(QStringLiteral("merge_3docs_mixed.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            int heartbeats = 0;
            const auto res = docA->organizePages(
                {{1, 0, 1}, {2, 90, 0}, {0, 180, 2}, {0, 0, 1}, {0, 270, 0}, {1, 0, 2}},
                f.handle(), {}, [&](uint64_t) { ++heartbeats; }, {bufB, bufC});
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
                !res.secondaryCatalogDropped || heartbeats < 4 ||
                !verifyReloadedPages(out, {
                    {410, 560, "B-2"},
                    {520, 360, "A-3"},
                    {450, 620, "C-1"},
                    {380, 540, "B-1"},
                    {440, 320, "A-1"},
                    {470, 640, "C-2"},
                })) {
                std::cerr << "[FAIL] Test 52: merge_3docs_mixed failed (heartbeats=" << heartbeats << ")" << std::endl;
                return 1;
            }
            // Verify live primary doc A remained completely untouched.
            if (docA->pageCount() != 3 ||
                std::abs(docA->pageSizePoints(0).first - 320.0) > 1.0 ||
                !QString::fromStdU16String(docA->getPage(0)->extractText().text).contains(QStringLiteral("A-1"))) {
                std::cerr << "[FAIL] Test 52: live primary doc was mutated after merge" << std::endl;
                return 1;
            }
        }

        // 5. No primary pages kept (FreshCreate path): [B-3, C-1(90), B-1].
        {
            const QString out = tdir.filePath(QStringLiteral("fresh_create_only_secondaries.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages(
                {{2, 0, 1}, {0, 90, 2}, {0, 0, 1}},
                f.handle(), {}, nullptr, {bufB, bufC});
            f.close();
            std::unique_ptr<pdf::IDocument> reloaded;
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::FreshCreate ||
                !res.secondaryCatalogDropped || res.catalogEntriesDropped ||
                !verifyReloadedPages(out, {
                    {430, 580, "B-3"}, {620, 450, "C-1"}, {380, 540, "B-1"}
                }, &reloaded)) {
                std::cerr << "[FAIL] Test 52: fresh_create_only_secondaries failed" << std::endl;
                return 1;
            }
            if (!reloaded->getOutline().empty()) {
                std::cerr << "[FAIL] Test 52: FreshCreate output unexpectedly preserved outlines" << std::endl;
                return 1;
            }
        }

        // 6. secondaryCatalogDropped triggers from /PageLabels + /Names /Dests even without outlines.
        {
            const QString out = tdir.filePath(QStringLiteral("merge_meta_sec.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, f.handle(), {}, nullptr, {bufMeta});
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok || !res.secondaryCatalogDropped ||
                !verifyReloadedPages(out, {{320, 440, "A-1"}, {350, 500, "M-1"}})) {
                std::cerr << "[FAIL] Test 52: meta secondary did not set secondaryCatalogDropped" << std::endl;
                return 1;
            }
        }

        // 7. Per-batch progress callbacks on >64 imported secondary pages + exact page order check.
        {
            auto bigSec = buildMinimalPagesPdf(75, "H");
            std::vector<pdf::PageSpec> specs;
            specs.push_back({0, 0, 0});
            for (int p = 0; p < 75; ++p) specs.push_back({p, 0, 1});
            const QString out = tdir.filePath(QStringLiteral("batch_heartbeat_75.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            int ticks = 0;
            const auto res = docA->organizePages(specs, f.handle(), {}, [&](uint64_t) { ++ticks; }, {bigSec});
            f.close();
            auto reloaded = pdf::createDocument();
            if (res.status != pdf::OrganizeStatus::Ok || ticks < 3 ||
                reloaded->loadFromFile(out.toStdString()) != pdf::DocumentError::None ||
                reloaded->pageCount() != 76 ||
                !QString::fromStdU16String(reloaded->getPage(1)->extractText().text).contains(QStringLiteral("H-1")) ||
                !QString::fromStdU16String(reloaded->getPage(65)->extractText().text).contains(QStringLiteral("H-65")) ||
                !QString::fromStdU16String(reloaded->getPage(75)->extractText().text).contains(QStringLiteral("H-75"))) {
                std::cerr << "[FAIL] Test 52: 75-page batch import or heartbeat check failed (ticks=" << ticks << ")" << std::endl;
                return 1;
            }
        }

        // 8. Primary kept widget pages retain their fields; widget-free page from a widget secondary imports cleanly.
        {
            auto docW = pdf::createDocument();
            if (docW->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_widgets.pdf")).toStdString()) != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 52: failed to load page_org_merge_widgets.pdf" << std::endl;
                return 1;
            }
            const QString outPrimaryWidget = tdir.filePath(QStringLiteral("primary_keeps_widget.pdf"));
            QFile f1(outPrimaryWidget);
            if (!f1.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res1 = docW->organizePages({{1, 0, 0}, {0, 0, 1}}, f1.handle(), {}, nullptr, {bufC});
            f1.close();
            std::unique_ptr<pdf::IDocument> rel1;
            if (res1.status != pdf::OrganizeStatus::Ok ||
                !verifyReloadedPages(outPrimaryWidget, {{490, 680, "W-2"}, {450, 620, "C-1"}}, &rel1) ||
                rel1->getPage(0)->listFormFields().size() != 1) {
                std::cerr << "[FAIL] Test 52: primary widget page was refused or lost its widget" << std::endl;
                return 1;
            }

            // Importing only widget-free page 0 ("W-1") from page_org_merge_widgets.pdf succeeds.
            const QString outSecCleanPage = tdir.filePath(QStringLiteral("sec_clean_page_of_widget_doc.pdf"));
            QFile f2(outSecCleanPage);
            if (!f2.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res2 = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, f2.handle(), {}, nullptr, {bufWidgets});
            f2.close();
            if (res2.status != pdf::OrganizeStatus::Ok ||
                !verifyReloadedPages(outSecCleanPage, {{320, 440, "A-1"}, {480, 660, "W-1"}})) {
                std::cerr << "[FAIL] Test 52: widget-free page from widget secondary was unexpectedly rejected" << std::endl;
                return 1;
            }
        }

        // 9. Encrypted primary (allowDecrypt=true) merging unencrypted secondary produces unencrypted output.
        {
            auto docEncPrim = pdf::createDocument();
            if (docEncPrim->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r4_allowed.pdf")).toStdString(), "userpw") != pdf::DocumentError::None) {
                std::cerr << "[FAIL] Test 52: failed to load r4_allowed" << std::endl;
                return 1;
            }
            const QString out = tdir.filePath(QStringLiteral("enc_primary_merged.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowDecrypt = true;
            const auto res = docEncPrim->organizePages({{0, 0, 0}, {1, 90, 1}}, f.handle(), opts, nullptr, {bufC});
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok ||
                res.outputPath != pdf::OrganizeOutputPath::PrimaryScratch ||
                !res.catalogEntriesDropped ||
                !verifyReloadedPages(out, {{400, 600, "PAGE 1"}, {640, 470, "C-2"}})) {
                std::cerr << "[FAIL] Test 52: encrypted primary merge with allowDecrypt failed" << std::endl;
                return 1;
            }
        }

        // 10. Worst-case 10,000-page secondary scan heartbeat verification (widget-scan + page-label loops).
        {
            auto sec10k = buildMinimalPagesPdf(10000);
            std::vector<pdf::PageSpec> specs10k;
            specs10k.reserve(10000);
            for (int p = 0; p < 10000; ++p) specs10k.push_back({p, 0, 1});
            const QString out = tdir.filePath(QStringLiteral("sec_10k_heartbeats.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            int enginePhaseTicks = 0;
            const auto t0 = std::chrono::steady_clock::now();
            const auto res = docA->organizePages(
                specs10k,
                f.handle(),
                {},
                [&](uint64_t bytes) {
                    if (bytes == 0) ++enginePhaseTicks;
                },
                {sec10k});
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            f.close();
            if (res.status != pdf::OrganizeStatus::Ok || enginePhaseTicks < 700) {
                std::cerr << "[FAIL] Test 52: 10,000-page secondary heartbeat check failed (status="
                          << static_cast<int>(res.status) << ", enginePhaseTicks=" << enginePhaseTicks << ")" << std::endl;
                return 1;
            }
            std::cout << "  -> Engine 10,000-page secondary organizePages completed in "
                      << elapsedMs << " ms (" << enginePhaseTicks << " engine phase ticks)" << std::endl;
        }

        std::cout << "  -> Passed: cross-doc insert, multi-doc merge, rotations, heartbeats, output paths, and catalog flags verified." << std::endl;
    }

    // --- TEST 53: Cross-Document Guards, Limits, Invalid Specs, Zero-Byte Invariant, Hostile Secondaries ---
    std::cout << "[TEST 53] Testing PdfiumDocument::organizePages cross-doc guards, caps, and hostile secondaries..." << std::endl;
    {
        const QDir rootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;

        auto loadBytes = [](const QString& path) -> std::shared_ptr<const std::vector<uint8_t>> {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return nullptr;
            const QByteArray raw = f.readAll();
            return std::make_shared<std::vector<uint8_t>>(
                reinterpret_cast<const uint8_t*>(raw.constData()),
                reinterpret_cast<const uint8_t*>(raw.constData()) + raw.size());
        };
        auto checkZeroBytes = [](const QString& p) -> bool {
            return QFileInfo(p).size() == 0;
        };

        auto docA = pdf::createDocument();
        if (docA->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_a.pdf")).toStdString()) != pdf::DocumentError::None) {
            return 1;
        }
        auto bufB = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_b.pdf")));
        auto bufC = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_c.pdf")));
        auto bufWidgets = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_widgets.pdf")));
        auto bufEnc = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_enc.pdf")));
        auto bufForms = loadBytes(rootDir.filePath(QStringLiteral("tests/fixtures/forms_identity_and_topology.pdf")));
        if (!bufB || !bufC || !bufWidgets || !bufEnc || !bufForms) return 1;

        // 1. Source count cap: 8 secondaries allowed (Ok), 9 secondaries refused (TooManySources, 0 bytes).
        {
            std::vector<std::shared_ptr<const std::vector<uint8_t>>> eightBufs(8, bufC);
            std::vector<pdf::PageSpec> ninePages = {{0, 0, 0}};
            for (int s = 1; s <= 8; ++s) ninePages.push_back({0, 0, s});
            const QString outOk = tdir.filePath(QStringLiteral("cap_8_ok.pdf"));
            QFile fOk(outOk);
            if (!fOk.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resOk = docA->organizePages(ninePages, fOk.handle(), {}, nullptr, eightBufs);
            fOk.close();
            auto reloadedOk = pdf::createDocument();
            if (resOk.status != pdf::OrganizeStatus::Ok ||
                reloadedOk->loadFromFile(outOk.toStdString()) != pdf::DocumentError::None ||
                reloadedOk->pageCount() != 9) {
                std::cerr << "[FAIL] Test 53: 8 secondary sources should succeed" << std::endl;
                return 1;
            }

            std::vector<std::shared_ptr<const std::vector<uint8_t>>> nineBufs(9, bufC);
            const QString outCap = tdir.filePath(QStringLiteral("cap_9_fail.pdf"));
            QFile fCap(outCap);
            if (!fCap.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resCap = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, fCap.handle(), {}, nullptr, nineBufs);
            fCap.close();
            if (resCap.status != pdf::OrganizeStatus::TooManySources || resCap.bytesWritten != 0 || !checkZeroBytes(outCap)) {
                std::cerr << "[FAIL] Test 53: >8 secondaries did not return TooManySources with 0 bytes" << std::endl;
                return 1;
            }
        }

        // 2. SourceOutOfRange: sourceId=-1, sourceId=1 with 0 buffers, sourceId=2 with 1 buffer.
        {
            const std::vector<std::pair<std::vector<pdf::PageSpec>, std::vector<std::shared_ptr<const std::vector<uint8_t>>>>> badSources = {
                {{{0, 0, -1}}, {bufC}},
                {{{0, 0, 1}}, {}},
                {{{0, 0, 0}, {0, 0, 2}}, {bufC}},
            };
            for (size_t i = 0; i < badSources.size(); ++i) {
                const QString out = tdir.filePath(QStringLiteral("bad_src_%1.pdf").arg(i));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = docA->organizePages(badSources[i].first, f.handle(), {}, nullptr, badSources[i].second);
                f.close();
                if (res.status != pdf::OrganizeStatus::SourceOutOfRange || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                    std::cerr << "[FAIL] Test 53: bad SourceOutOfRange case " << i << " wrote bytes or wrong status" << std::endl;
                    return 1;
                }
            }
        }

        // 3. SecondaryInvalid: nullptr buffer, empty buffer, corrupt bytes.
        {
            auto emptyBuf = std::make_shared<std::vector<uint8_t>>();
            const std::string garbage = "NOT_A_PDF_AT_ALL_0123456789";
            auto corruptBuf = std::make_shared<std::vector<uint8_t>>(garbage.begin(), garbage.end());
            const std::shared_ptr<const std::vector<uint8_t>> badBufs[] = {nullptr, emptyBuf, corruptBuf};
            for (int i = 0; i < 3; ++i) {
                const QString out = tdir.filePath(QStringLiteral("sec_invalid_%1.pdf").arg(i));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, f.handle(), {}, nullptr, {badBufs[i]});
                f.close();
                if (res.status != pdf::OrganizeStatus::SecondaryInvalid || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                    std::cerr << "[FAIL] Test 53: SecondaryInvalid case " << i << " failed (status="
                              << static_cast<int>(res.status) << ")" << std::endl;
                    return 1;
                }
            }
        }

        // 4. SecondaryEncrypted: encrypted secondary refused with SecondaryEncrypted & 0 bytes (even when allowDecrypt=true on options).
        {
            const QString out = tdir.filePath(QStringLiteral("sec_enc.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions opts;
            opts.allowDecrypt = true; // Primary allowDecrypt must NOT bypass encrypted secondary refusal.
            const auto res = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, f.handle(), opts, nullptr, {bufEnc});
            f.close();
            if (res.status != pdf::OrganizeStatus::SecondaryEncrypted || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                std::cerr << "[FAIL] Test 53: encrypted secondary was not refused with SecondaryEncrypted and 0 bytes" << std::endl;
                return 1;
            }
        }

        // 5. WidgetPagesUnsupported: secondary page containing /Widget annotations refused with 0 bytes.
        {
            for (const auto& [name, secBuf, secIdx] : std::vector<std::tuple<const char*, std::shared_ptr<const std::vector<uint8_t>>, int>>{
                     {"merge_widgets", bufWidgets, 1},
                     {"forms_identity", bufForms, 0},
                 }) {
                const QString out = tdir.filePath(QStringLiteral("sec_widget_%1.pdf").arg(QString::fromLatin1(name)));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = docA->organizePages({{0, 0, 0}, {secIdx, 0, 1}}, f.handle(), {}, nullptr, {secBuf});
                f.close();
                if (res.status != pdf::OrganizeStatus::WidgetPagesUnsupported || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                    std::cerr << "[FAIL] Test 53: widget secondary " << name
                              << " was not refused with WidgetPagesUnsupported and 0 bytes (status="
                              << static_cast<int>(res.status) << ")" << std::endl;
                    return 1;
                }
            }
        }

        // 6. Duplicate (sourceId, sourceIndex) pairs rejected vs same sourceIndex across distinct sourceIds allowed, plus secondary out-of-range page index.
        {
            const std::vector<std::vector<pdf::PageSpec>> dupSpecs = {
                {{0, 0, 1}, {0, 90, 1}},
                {{0, 0, 0}, {0, 0, 1}, {0, 180, 0}},
                {{0, 0, 0}, {9, 0, 1}}, // sec page index out of bounds
            };
            for (size_t i = 0; i < dupSpecs.size(); ++i) {
                const QString out = tdir.filePath(QStringLiteral("dup_or_oob_%1.pdf").arg(i));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = docA->organizePages(dupSpecs[i], f.handle(), {}, nullptr, {bufB});
                f.close();
                if (res.status != pdf::OrganizeStatus::InvalidSpec || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                    std::cerr << "[FAIL] Test 53: duplicate/OOB secondary spec " << i
                              << " did not return InvalidSpec with 0 bytes" << std::endl;
                    return 1;
                }
            }

            // Control: index 0 from sourceId 0, 1, 2 is unique by (sourceId, sourceIndex) pair.
            const QString outSameIdx = tdir.filePath(QStringLiteral("same_idx_distinct_src.pdf"));
            QFile fOk(outSameIdx);
            if (!fOk.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resOk = docA->organizePages({{0, 0, 0}, {0, 0, 1}, {0, 0, 2}}, fOk.handle(), {}, nullptr, {bufB, bufC});
            fOk.close();
            if (resOk.status != pdf::OrganizeStatus::Ok || resOk.bytesWritten == 0) {
                std::cerr << "[FAIL] Test 53: same sourceIndex across distinct sourceIds unexpectedly failed" << std::endl;
                return 1;
            }
        }

        // 7. Total output page count > kMaxOrganizedPages (10000) across sources -> InvalidSpec, 0 bytes.
        {
            auto makeBlankPagesPdf = [](int kPages) -> std::shared_ptr<const std::vector<uint8_t>> {
                std::string out = "%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n2 0 obj\n<< /Type /Pages /Kids [";
                std::vector<size_t> offs(static_cast<size_t>(kPages + 3), 0);
                for (int p = 0; p < kPages; ++p) {
                    if (p > 0) out += ' ';
                    out += std::to_string(p + 3) + " 0 R";
                }
                out += "] /Count " + std::to_string(kPages) + " >>\nendobj\n";
                offs[1] = 9;
                offs[2] = out.find("2 0 obj");
                for (int p = 0; p < kPages; ++p) {
                    offs[static_cast<size_t>(p + 3)] = out.size();
                    out += std::to_string(p + 3) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>\nendobj\n";
                }
                const size_t xrefPos = out.size();
                out += "xref\n0 " + std::to_string(kPages + 3) + "\n0000000000 65535 f \n";
                for (int i = 1; i <= kPages + 2; ++i) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", offs[static_cast<size_t>(i)]);
                    out += buf;
                }
                out += "trailer\n<< /Size " + std::to_string(kPages + 3) + " /Root 1 0 R >>\nstartxref\n" +
                       std::to_string(xrefPos) + "\n%%EOF\n";
                return std::make_shared<std::vector<uint8_t>>(out.begin(), out.end());
            };
            auto buf5001 = makeBlankPagesPdf(5001);
            std::vector<pdf::PageSpec> overCap;
            overCap.reserve(10002);
            for (int p = 0; p < 5001; ++p) overCap.push_back({p, 0, 1});
            for (int p = 0; p < 5001; ++p) overCap.push_back({p, 0, 2});
            const QString out = tdir.filePath(QStringLiteral("overcap_10002.pdf"));
            QFile f(out);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto res = docA->organizePages(overCap, f.handle(), {}, nullptr, {buf5001, buf5001});
            f.close();
            if (res.status != pdf::OrganizeStatus::InvalidSpec || res.bytesWritten != 0 || !checkZeroBytes(out)) {
                std::cerr << "[FAIL] Test 53: 10002-page cross-doc spec did not return InvalidSpec with 0 bytes" << std::endl;
                return 1;
            }
        }

        // 8. Existing primary guards still run first even when secondary pages are present or keptPrimaryCount == 0.
        {
            auto docPerm = pdf::createDocument();
            if (docPerm->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r3_denied.pdf")).toStdString(), "userpw") != pdf::DocumentError::None) return 1;
            const QString outPerm = tdir.filePath(QStringLiteral("guard_perm_sec.pdf"));
            QFile fPerm(outPerm);
            if (!fPerm.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            pdf::OrganizeOptions optsDecrypt;
            optsDecrypt.allowDecrypt = true;
            const auto resPerm = docPerm->organizePages({{0, 0, 1}}, fPerm.handle(), optsDecrypt, nullptr, {bufC});
            fPerm.close();
            if (resPerm.status != pdf::OrganizeStatus::PermissionDenied || !checkZeroBytes(outPerm)) {
                std::cerr << "[FAIL] Test 53: PermissionDenied primary guard bypassed with secondary" << std::endl;
                return 1;
            }

            auto docSigned = pdf::createDocument();
            if (docSigned->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/redaction/signed.pdf")).toStdString()) != pdf::DocumentError::None) return 1;
            const QString outSig = tdir.filePath(QStringLiteral("guard_sig_sec.pdf"));
            QFile fSig(outSig);
            if (!fSig.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resSig = docSigned->organizePages({{0, 0, 1}}, fSig.handle(), {}, nullptr, {bufEnc}); // Signed runs before encrypted secondary!
            fSig.close();
            if (resSig.status != pdf::OrganizeStatus::SignedNotAcknowledged || !checkZeroBytes(outSig)) {
                std::cerr << "[FAIL] Test 53: SignedNotAcknowledged guard did not run before secondary validation" << std::endl;
                return 1;
            }

            auto docEnc = pdf::createDocument();
            if (docEnc->loadFromFile(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_perm_r4_allowed.pdf")).toStdString(), "userpw") != pdf::DocumentError::None) return 1;
            const QString outEnc = tdir.filePath(QStringLiteral("guard_enc_sec.pdf"));
            QFile fEnc(outEnc);
            if (!fEnc.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resEnc = docEnc->organizePages({{0, 0, 1}}, fEnc.handle(), {}, nullptr, {bufC});
            fEnc.close();
            if (resEnc.status != pdf::OrganizeStatus::EncryptedNotAcknowledged || !checkZeroBytes(outEnc)) {
                std::cerr << "[FAIL] Test 53: EncryptedNotAcknowledged guard did not run before secondary import" << std::endl;
                return 1;
            }

            pdf::PdfiumDocument::setDescriptorStreamThresholdForTesting(64);
            QFile srcF(rootDir.filePath(QStringLiteral("tests/fixtures/page_org_merge_a.pdf")));
            if (!srcF.open(QIODevice::ReadOnly)) return 1;
            auto docStreamed = pdf::createDocument();
            const auto streamErr = docStreamed->loadFromDescriptor(srcF.handle(), "", false);
            srcF.close();
            pdf::PdfiumDocument::resetDescriptorStreamThresholdForTesting();
            if (streamErr != pdf::DocumentError::None) return 1;
            const QString outStream = tdir.filePath(QStringLiteral("guard_stream_sec.pdf"));
            QFile fStream(outStream);
            if (!fStream.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
            const auto resStream = docStreamed->organizePages({{0, 0, 1}}, fStream.handle(), {}, nullptr, {bufC});
            fStream.close();
            if (resStream.status != pdf::OrganizeStatus::StreamedSourceUnsupported || !checkZeroBytes(outStream)) {
                std::cerr << "[FAIL] Test 53: StreamedSourceUnsupported guard did not fire with secondary" << std::endl;
                return 1;
            }
        }

        // 9. Hostile fixtures reused as secondary sources: no crash/hang, clean status, zero-byte failure invariant.
        {
            const char* hostileSecNames[] = {
                "tests/fixtures/hostile_form_cycles_and_malformed.pdf",
                "tests/fixtures/hostile_form_many_widgets.pdf",
                "tests/fixtures/hostile_form_oversize_values.pdf",
                "tests/fixtures/hostile_form_deep_hierarchy.pdf",
                "tests/fixtures/hostile_form_long_names.pdf",
                "tests/fixtures/redaction/pagetree_loop.pdf",
                "tests/fixtures/redaction/lying_length.pdf",
                "tests/fixtures/redaction/form_recursion.pdf",
                "tests/fixtures/redaction/huge_page.pdf",
            };
            for (const char* name : hostileSecNames) {
                auto hBuf = loadBytes(rootDir.filePath(QString::fromLatin1(name)));
                if (!hBuf) {
                    std::cerr << "[FAIL] Test 53: missing hostile fixture " << name << std::endl;
                    return 1;
                }
                const QString out = tdir.filePath(QStringLiteral("hostile_sec_%1.pdf")
                    .arg(QFileInfo(QString::fromLatin1(name)).baseName()));
                QFile f(out);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
                const auto res = docA->organizePages({{0, 0, 0}, {0, 0, 1}}, f.handle(), {}, nullptr, {hBuf});
                f.close();
                const bool validOutcome =
                    (res.status == pdf::OrganizeStatus::Ok && res.bytesWritten > 0 && QFileInfo(out).size() > 0) ||
                    (res.status != pdf::OrganizeStatus::Ok && res.bytesWritten == 0 && QFileInfo(out).size() == 0);
                if (!validOutcome) {
                    std::cerr << "[FAIL] Test 53: hostile secondary " << name
                              << " produced inconsistent status=" << static_cast<int>(res.status)
                              << " bytes=" << res.bytesWritten
                              << " fileSize=" << QFileInfo(out).size() << std::endl;
                    return 1;
                }
                if (res.status == pdf::OrganizeStatus::Ok) {
                    auto rel = pdf::createDocument();
                    if (rel->loadFromFile(out.toStdString()) != pdf::DocumentError::None || rel->pageCount() != 2) {
                        std::cerr << "[FAIL] Test 53: hostile secondary " << name
                                  << " claimed Ok but output failed reload" << std::endl;
                        return 1;
                    }
                }
            }
        }

        std::cout << "  -> Passed: cross-doc guards, caps, invalid specs, zero-byte failures, and hostile secondaries verified." << std::endl;
    }

    // --- TEST 54: Persistent Single-Page Rotate/Crop Validation, Inherited Attributes & Incremental Save (T53b) ---
    std::cout << "[TEST 54] Testing setPageRotation/setPageCropBox, inherited boxes, and incremental prefix..." << std::endl;
    {
        QTemporaryDir tdir;
        if (!tdir.isValid()) return 1;

        // Build PDF with inherited /MediaBox, /CropBox, /Rotate on /Pages parent node + Outline, Form, Annot.
        auto writeInheritedPdf = [](const QString& path) -> bool {
            std::vector<QByteArray> objs(9);
            objs[1] = "<< /Type /Catalog /Pages 2 0 R /Outlines 5 0 R /AcroForm << /Fields [6 0 R] >> >>";
            objs[2] = "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] /CropBox [40 50 540 700] /Rotate 90 >>";
            objs[3] = "<< /Type /Page /Parent 2 0 R /Resources << /Font << /F1 7 0 R >> >> /Contents 8 0 R /Annots [6 0 R] >>";
            objs[4] = "<< /Title (Page 1 Bookmark) /Parent 5 0 R /Dest [3 0 R /Fit] >>";
            objs[5] = "<< /Type /Outlines /First 4 0 R /Last 4 0 R /Count 1 >>";
            objs[6] = "<< /Type /Annot /Subtype /Widget /FT /Tx /T (City) /V (Original) /Rect [100 200 300 240] /P 3 0 R >>";
            objs[7] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
            const QByteArray stream = "BT /F1 18 Tf 120 300 Td (Inherited Box Content) Tj ET";
            objs[8] = "<< /Length " + QByteArray::number(stream.size()) + " >>\nstream\n" + stream + "\nendstream";

            QByteArray pdf("%PDF-1.4\n");
            std::vector<qint64> offs(objs.size(), 0);
            for (size_t i = 1; i < objs.size(); ++i) {
                offs[i] = pdf.size();
                pdf += QByteArray::number(static_cast<qint64>(i)) + " 0 obj\n" + objs[i] + "\nendobj\n";
            }
            const qint64 xref = pdf.size();
            pdf += "xref\n0 " + QByteArray::number(static_cast<qint64>(objs.size())) + "\n0000000000 65535 f \n";
            for (size_t i = 1; i < offs.size(); ++i) {
                pdf += QByteArray::number(offs[i]).rightJustified(10, '0') + " 00000 n \n";
            }
            pdf += "trailer\n<< /Size " + QByteArray::number(static_cast<qint64>(objs.size())) +
                   " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
            QFile f(path);
            return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(pdf) == pdf.size();
        };

        const QString inheritedPath = tdir.filePath(QStringLiteral("inherited.pdf"));
        if (!writeInheritedPdf(inheritedPath)) return 1;
        QByteArray origBytes;
        {
            QFile sf(inheritedPath);
            if (!sf.open(QIODevice::ReadOnly)) return 1;
            origBytes = sf.readAll();
        }

        auto d = pdf::createDocument();
        if (d->loadFromFile(inheritedPath.toStdString()) != pdf::DocumentError::None) return 1;
        const auto g0 = d->pageGeometry(0);
        if (!g0.isValid() || g0.rotation != 1 || !g0.mediaBoxUnresolved ||
            std::abs(g0.left - 40.0) > 1e-3 || std::abs(g0.top - 700.0) > 1e-3 ||
            std::abs(g0.mediaRight - 540.0) > 1e-3) {
            std::cerr << "[FAIL] Test 54: open-path inherited geometry was not left lazy/unresolved with visible box fallback" << std::endl;
            return 1;
        }
        const auto gResolved = d->resolvePageGeometry(0);
        if (!gResolved.isValid() || gResolved.mediaBoxUnresolved || !gResolved.hasExplicitCrop ||
            std::abs(gResolved.mediaRight - 612.0) > 1e-3 ||
            d->pageGeometry(0).mediaBoxUnresolved ||
            std::abs(d->pageGeometry(0).mediaRight - 612.0) > 1e-3) {
            std::cerr << "[FAIL] Test 54: resolvePageGeometry failed to resolve and cache inherited /MediaBox and /CropBox" << std::endl;
            return 1;
        }
        // Fail-closed engine checks (plus direct crop without prior resolvePageGeometry validates against true MediaBox!)
        {
            auto dLazyCrop = pdf::createDocument();
            if (dLazyCrop->loadFromFile(inheritedPath.toStdString()) != pdf::DocumentError::None ||
                !dLazyCrop->pageGeometry(0).mediaBoxUnresolved) {
                std::cerr << "[FAIL] Test 54: fresh open did not start unresolved" << std::endl;
                return 1;
            }
            if (!dLazyCrop->setPageCropBox(0, {10.0, 10.0, 590.0, 750.0}) ||
                dLazyCrop->pageGeometry(0).mediaBoxUnresolved ||
                std::abs(dLazyCrop->pageGeometry(0).mediaRight - 612.0) > 1e-3) {
                std::cerr << "[FAIL] Test 54: direct crop failed to resolve and validate against true inherited MediaBox" << std::endl;
                return 1;
            }
            if (dLazyCrop->setPageCropBox(0, {10.0, 10.0, 613.0, 750.0})) {
                std::cerr << "[FAIL] Test 54: crop outside resolved MediaBox was accepted" << std::endl;
                return 1;
            }
        }
        // Fail-closed engine checks
        if (d->setPageRotation(-1, 90) || d->setPageRotation(1, 90) || d->setPageRotation(0, 45) ||
            d->setPageCropBox(0, {std::numeric_limits<double>::quiet_NaN(), 10, 200, 200}) ||
            d->setPageCropBox(0, {10, 10, std::numeric_limits<double>::infinity(), 200}) ||
            d->setPageCropBox(0, {100, 100, 50, 200}) ||
            d->setPageCropBox(0, {100, 100, 100.5, 200}) ||
            d->setPageCropBox(0, {-1, 10, 200, 200}) ||
            d->setPageCropBox(0, {10, 10, 613, 200})) {
            std::cerr << "[FAIL] Test 54: PdfiumDocument accepted invalid rotation or crop box" << std::endl;
            return 1;
        }

        // Explicitly setting rotation to 0 must write /Rotate 0 on incremental save, and new crop overrides inherited box
        if (!d->setPageRotation(0, 0) || !d->setPageCropBox(0, {100.0, 120.0, 400.0, 580.0})) {
            std::cerr << "[FAIL] Test 54: valid rotation/crop rejected on inherited page" << std::endl;
            return 1;
        }
        const QString outPath = tdir.filePath(QStringLiteral("inherited_saved.pdf"));
        QFile outF(outPath);
        if (!outF.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 1;
        uint64_t written = 0;
        if (!d->saveAsCopy(outF.handle(), true, written) || written == 0) {
            outF.close();
            std::cerr << "[FAIL] Test 54: incremental save failed" << std::endl;
            return 1;
        }
        outF.close();

        QByteArray savedBytes;
        {
            QFile sf(outPath);
            if (!sf.open(QIODevice::ReadOnly)) return 1;
            savedBytes = sf.readAll();
        }
        if (!savedBytes.startsWith(origBytes)) {
            std::cerr << "[FAIL] Test 54: incremental prefix broken" << std::endl;
            return 1;
        }
        if (!savedBytes.mid(origBytes.size()).contains("/Rotate 0")) {
            std::cerr << "[FAIL] Test 54: explicit /Rotate 0 missing from incremental update" << std::endl;
            return 1;
        }

        auto reopened = pdf::createDocument();
        if (reopened->loadFromFile(outPath.toStdString()) != pdf::DocumentError::None) return 1;
        const auto gAfter = reopened->pageGeometry(0);
        if (gAfter.rotation != 0 || !gAfter.hasExplicitCrop ||
            std::abs(gAfter.left - 100.0) > 1e-3 || std::abs(gAfter.top - 580.0) > 1e-3 ||
            reopened->getOutline().empty()) {
            std::cerr << "[FAIL] Test 54: reopened geometry or outlines not preserved" << std::endl;
            return 1;
        }
        if (auto p0 = reopened->getPage(0); !p0 || p0->listAnnotations().empty() || p0->listFormFields().empty()) {
            std::cerr << "[FAIL] Test 54: reopened annotations or forms lost" << std::endl;
            return 1;
        }

        // RenderWorker wrong-docId & placeholder checks
        pdf::RenderWorker worker;
        if (worker.setPageGeometrySync(999, 0, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}).success) {
            std::cerr << "[FAIL] Test 54: RenderWorker accepted wrong documentId" << std::endl;
            return 1;
        }
        if (worker.openDocumentSync(540, outPath.toStdString()).error != pdf::DocumentError::None) return 1;
        if (worker.setPageGeometrySync(541, 0, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}).success ||
            worker.setPageGeometrySync(540, -1, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}).success ||
            worker.setPageGeometrySync(540, 1, pdf::ipc::SetPageGeometryAction::Rotate, 90, {}).success ||
            worker.setPageGeometrySync(540, 0, pdf::ipc::SetPageGeometryAction::Rotate, 135, {}).success ||
            worker.setPageGeometrySync(540, 0, pdf::ipc::SetPageGeometryAction::Crop, 0,
                                           {0, 0, 0.5, 50}).success) {
            std::cerr << "[FAIL] Test 54: RenderWorker accepted hostile geometry request" << std::endl;
            return 1;
        }
        worker.closeDocumentSync();
        worker.stop();

        // 54b. 1,000-page inherited-MediaBox fixture sharing ~1 MB image stays unresolved at open & resolves single page on crop
        const QDir fixtureRootDir = QFileInfo(QString::fromStdString(samplePath)).dir();
        const QString largeFixturePath =
            fixtureRootDir.filePath(QStringLiteral("tests/fixtures/inherited_mediabox_1000p.pdf"));
        if (!QFileInfo::exists(largeFixturePath)) {
            std::cerr << "[FAIL] Test 54b: missing fixture " << largeFixturePath.toStdString() << std::endl;
            return 1;
        }
        auto largeDoc = pdf::createDocument();
        if (largeDoc->loadFromFile(largeFixturePath.toStdString()) != pdf::DocumentError::None ||
            largeDoc->pageCount() != 1000) {
            std::cerr << "[FAIL] Test 54b: failed to open 1,000-page inherited MediaBox fixture" << std::endl;
            return 1;
        }
        const auto gLarge0 = largeDoc->pageGeometry(0);
        const auto gLarge999 = largeDoc->pageGeometry(999);
        if (!gLarge0.mediaBoxUnresolved || !gLarge999.mediaBoxUnresolved ||
            std::abs(gLarge0.mediaRight - 540.0) > 1e-3 ||
            std::abs(gLarge999.mediaRight - 540.0) > 1e-3) {
            std::cerr << "[FAIL] Test 54b: 1,000-page inherited MediaBox was eagerly resolved at open" << std::endl;
            return 1;
        }
        if (!largeDoc->setPageCropBox(500, {10.0, 10.0, 590.0, 750.0}) ||
            largeDoc->setPageCropBox(500, {10.0, 10.0, 613.0, 750.0}) ||
            largeDoc->setPageCropBox(501, {-1.0, 10.0, 500.0, 700.0})) {
            std::cerr << "[FAIL] Test 54b: crop validation against true inherited MediaBox failed on page 500" << std::endl;
            return 1;
        }
        const auto gLarge500After = largeDoc->pageGeometry(500);
        if (gLarge500After.mediaBoxUnresolved || std::abs(gLarge500After.mediaRight - 612.0) > 1e-3 ||
            !largeDoc->pageGeometry(0).mediaBoxUnresolved) {
            std::cerr << "[FAIL] Test 54b: per-page lazy resolution leaked or failed to cache page 500" << std::endl;
            return 1;
        }

        std::cout << "  -> Passed: persistent rotate/crop engine validation, inherited attrs, lazy 1000p MediaBox, and incremental save verified." << std::endl;
    }

    std::cout << "========================================" << std::endl;
    std::cout << " ALL 53 TESTS PASSED SUCCESSFULLY!      " << std::endl;
    std::cout << "========================================" << std::endl;
    return 0;
}

