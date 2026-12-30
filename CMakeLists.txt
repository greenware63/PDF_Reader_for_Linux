cmake_minimum_required(VERSION 3.24)
project(pdf-reader LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Sanitizer option (test-only; never ship with sanitizers enabled)
# Usage: -DENABLE_SANITIZERS=asan  or  -DENABLE_SANITIZERS=tsan
set(ENABLE_SANITIZERS "OFF" CACHE STRING "Enable sanitizer: OFF|asan|tsan")
set(SANITIZER_VALID_VALUES "OFF;asan;tsan")
if(NOT ENABLE_SANITIZERS IN_LIST SANITIZER_VALID_VALUES)
    message(FATAL_ERROR "ENABLE_SANITIZERS must be one of: ${SANITIZER_VALID_VALUES} (got: ${ENABLE_SANITIZERS})")
endif()

if(ENABLE_SANITIZERS STREQUAL "asan")
    message(STATUS "Sanitizer: AddressSanitizer + UndefinedBehaviorSanitizer")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
elseif(ENABLE_SANITIZERS STREQUAL "tsan")
    message(STATUS "Sanitizer: ThreadSanitizer")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
else()
    message(STATUS "Sanitizer: none (shipping configuration)")
endif()

# Compiler warnings and security hardening flags
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_compile_options(-fstack-protector-strong)
        # Explicit linker hardening: PIE, full RELRO, immediate symbol resolution
        add_compile_options(-fPIE)
        add_link_options(-pie -Wl,-z,relro,-z,now)

        # Verify glibc >= 2.33 before enabling _FORTIFY_SOURCE=3
        include(CheckCXXSourceCompiles)
        check_cxx_source_compiles("
            #include <features.h>
            #if !defined(__GLIBC__) || (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 33))
            #error \"glibc >= 2.33 required for _FORTIFY_SOURCE=3\"
            #endif
            int main() { return 0; }
        " GLIBC_SUPPORTS_FORTIFY_3)

        if(GLIBC_SUPPORTS_FORTIFY_3)
            # _FORTIFY_SOURCE requires compiler optimization enabled (-O1, -O2, -O3, -Os)
            # Only enable in optimized Release-like configurations
            add_compile_options(
                $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-U_FORTIFY_SOURCE>
                $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-D_FORTIFY_SOURCE=3>
            )
        endif()
    endif()
    if(UNIX AND NOT APPLE)
        add_compile_definitions(_GLIBCXX_ASSERTIONS)
    endif()
endif()

# Qt MOC / UIC / RCC automation
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# Optional Windows fallback if CMAKE_PREFIX_PATH is not set by user environment
if(WIN32 AND NOT DEFINED CMAKE_PREFIX_PATH AND NOT DEFINED ENV{CMAKE_PREFIX_PATH} AND NOT DEFINED ENV{Qt6_DIR})
    if(EXISTS "C:/Qt/6.7.2/mingw_64")
        list(PREPEND CMAKE_PREFIX_PATH "C:/Qt/6.7.2/mingw_64")
    endif()
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network PrintSupport)

# Fetch prebuilt PDFium binaries with cryptographic SHA256 hash verification
include(FetchContent)

set(PDFIUM_TAG "chromium/8100")
if(WIN32)
    set(PDFIUM_ARCHIVE "pdfium-win-x64.tgz")
    set(PDFIUM_HASH "51621bcc1d9be9ea448f4b84b0516862b928e3968d3fca899af1a6d6e2848d6d")
elseif(APPLE)
    message(FATAL_ERROR "macOS is not currently supported in this Linux-focused workstation build.")
else()
    set(PDFIUM_ARCHIVE "pdfium-linux-x64.tgz")
    set(PDFIUM_HASH "1c1894a12d4d96ee01400c3874444126254180c5c7d2ab628576b67f8120320a")
endif()

set(PDFIUM_DOWNLOAD_URL "https://github.com/bblanchon/pdfium-binaries/releases/download/${PDFIUM_TAG}/${PDFIUM_ARCHIVE}")

message(STATUS "Configuring PDFium from ${PDFIUM_DOWNLOAD_URL}")

if(NOT FETCHCONTENT_SOURCE_DIR_PDFIUM_BINARIES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/pdfium_extracted/lib")
    set(FETCHCONTENT_SOURCE_DIR_PDFIUM_BINARIES "${CMAKE_CURRENT_SOURCE_DIR}/pdfium_extracted" CACHE PATH "" FORCE)
endif()

FetchContent_Declare(
    pdfium_binaries
    URL ${PDFIUM_DOWNLOAD_URL}
    URL_HASH SHA256=${PDFIUM_HASH}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_MakeAvailable(pdfium_binaries)

# Define imported target for PDFium
add_library(pdfium SHARED IMPORTED GLOBAL)
set_target_properties(pdfium PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${pdfium_binaries_SOURCE_DIR}/include"
)

if(WIN32)
    set_target_properties(pdfium PROPERTIES
        IMPORTED_LOCATION "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
        IMPORTED_IMPLIB "${pdfium_binaries_SOURCE_DIR}/lib/pdfium.dll.lib"
    )
else()
    set_target_properties(pdfium PROPERTIES
        IMPORTED_LOCATION "${pdfium_binaries_SOURCE_DIR}/lib/libpdfium.so"
    )
endif()

# Standalone Layout library (Pure C++20, 0 Qt, 0 PDFium dependencies)
add_library(pdf_layout STATIC
    include/layout/DocumentLayout.h
    src/layout/DocumentLayout.cpp
)

target_include_directories(pdf_layout PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Standalone in-memory Tile Cache library (Pure C++20, 0 Qt, 0 PDFium dependencies)
add_library(pdf_cache STATIC
    include/cache/TileCache.h
    src/cache/TileCache.cpp
)

target_include_directories(pdf_cache PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Standalone signature structure validation library (Pure C++20, 0 Qt, 0 OpenSSL, 0 PDFium dependencies; T57/T58)
add_library(pdf_sig_structure STATIC
    include/sig/SignatureTypes.h
    include/sig/ByteRangeValidator.h
    include/sig/ContentsExtractor.h
    include/sig/DerBoundsScanner.h
    include/sig/DigestSession.h
    include/sig/CoverageAnalyzer.h
    include/sig/BadgeDerivation.h
    include/sig/CaBundleDiscovery.h
    include/sig/VerifierProtocol.h
    src/sig/ByteRangeValidator.cpp
    src/sig/ContentsExtractor.cpp
    src/sig/DerBoundsScanner.cpp
    src/sig/DigestSession.cpp
    src/sig/CoverageAnalyzer.cpp
    src/sig/BadgeDerivation.cpp
    src/sig/CaBundleDiscovery.cpp
    src/sig/VerifierProtocol.cpp
)

target_include_directories(pdf_sig_structure PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(UNIX)
    find_package(OpenSSL REQUIRED)

    # Pure Qt-free, OpenSSL-free runner library for spawning and communicating with pdf_sig_verifier (T58)
    add_library(pdf_sig_runner STATIC
        include/sig/VerifierRunner.h
        src/sig/VerifierRunner.cpp
    )
    target_include_directories(pdf_sig_runner PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(pdf_sig_runner PUBLIC
        pdf_sig_structure
    )

    # Isolated Qt-free OpenSSL signature verification helper (T58; only binary linking OpenSSL::Crypto)
    add_executable(pdf_sig_verifier
        src/sig/CmsVerifier.h
        src/sig/CmsVerifier.cpp
        src/sig/VerifierSandbox.h
        src/sig/VerifierSandbox.cpp
        src/sig/verifier_main.cpp
    )
    target_include_directories(pdf_sig_verifier PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sig
    )
    target_link_libraries(pdf_sig_verifier PRIVATE
        pdf_sig_structure
        OpenSSL::Crypto
    )
endif()

# Burn-in redaction engine (see docs/REDACTION.md). Pure C++20, PDFium only: no Qt, no UI.
add_library(pdf_redact STATIC
    include/redact/Redaction.h
    src/redact/Redaction.cpp
)

target_include_directories(pdf_redact PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(pdf_redact PUBLIC
    pdfium
)

# Standalone IPC library for protocol messages and serialization
add_library(pdf_ipc STATIC
    include/ipc/IpcProtocol.h
    include/ipc/IpcMessages.h
    src/ipc/IpcMessages.cpp
    src/ipc/WorkerClient.h
    src/ipc/WorkerClient.cpp
    include/engine/EditLog.h
    src/engine/EditLog.cpp
)

target_include_directories(pdf_ipc PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(pdf_ipc PUBLIC
    pdf_layout
    pdf_cache
    Qt6::Core
    Qt6::Network
)


# Core engine library
add_library(pdf_engine STATIC
    include/engine/IDocument.h
    include/engine/IPage.h
    include/engine/PixelBuffer.h
    include/engine/PageText.h
    include/engine/SearchTypes.h
    include/engine/OutlineTypes.h
    include/engine/SignatureMetadata.h
    include/engine/RenderWorker.h
    src/engine/SearchText.h
    src/engine/SearchText.cpp
    src/engine/PdfiumDocument.h
    src/engine/PdfiumDocument.cpp
    src/engine/PdfiumPage.h
    src/engine/PdfiumPage.cpp
    src/engine/RenderWorker.cpp
)

target_include_directories(pdf_engine PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(pdf_engine PUBLIC
    pdf_layout
    pdf_cache
    pdf_redact
    pdf_ipc
    Qt6::Core
    Qt6::Gui
    pdfium
)

# Isolated PDFium rendering engine worker process
add_executable(pdf_worker
    src/worker/main.cpp
    src/worker/WorkerServer.h
    src/worker/WorkerServer.cpp
)

target_include_directories(pdf_worker PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(pdf_worker PRIVATE
    pdf_ipc
    pdf_engine
    Qt6::Core
    Qt6::Network
)

option(ENABLE_TEST_HOOKS "Enable test-only hooks in worker (fault injection). OFF for shipping builds." OFF)
option(INSTALL_SANDBOX_SELFTEST "Also install test_worker_ipc and its fixtures so the confinement tests can run inside a package sandbox (Flatpak). OFF for shipping builds." OFF)
if(ENABLE_TEST_HOOKS)
    message(WARNING "ENABLE_TEST_HOOKS=ON: worker fault-injection hooks are compiled in. Do not ship this build.")
    target_compile_definitions(pdf_worker PRIVATE PDF_WORKER_TEST_HOOKS=1)
    target_compile_definitions(pdf_engine PUBLIC PDF_WORKER_TEST_HOOKS=1)
    target_compile_definitions(pdf_ipc PUBLIC PDF_WORKER_TEST_HOOKS=1)
else()
    message(STATUS "ENABLE_TEST_HOOKS=OFF: shipping worker configuration.")
endif()

# Main desktop application executable
add_executable(pdf-reader
    main.cpp
    src/ui/ColorMode.h
    src/ui/ImageUtils.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PdfViewerWidget.h
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
)

target_include_directories(pdf-reader PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(pdf-reader PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(pdf-reader PRIVATE pdf_sig_runner)
    add_dependencies(pdf-reader pdf_sig_verifier)
endif()
add_dependencies(pdf-reader pdf_worker)

# Backward-compatibility alias for CLion workspace
add_executable(PDf_Reader_for_Linux ALIAS pdf-reader)

# Test executables for headless automated verification
add_executable(test_render
    test_render.cpp
)

target_link_libraries(test_render PRIVATE
    pdf_engine
)
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_render PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()

# Standalone layout test (links solely to pdf_layout, 0 Qt, 0 PDFium)
add_executable(test_layout
    test_layout.cpp
)

target_link_libraries(test_layout PRIVATE
    pdf_layout
)

# Standalone tile cache test (links solely to pdf_cache, 0 Qt, 0 PDFium)
add_executable(test_tile_cache
    test_tile_cache.cpp
)

target_link_libraries(test_tile_cache PRIVATE
    pdf_cache
)

# Viewport Widget headless test (subclasses QAbstractScrollArea)
add_executable(test_widget
    test_widget.cpp
    src/ui/ColorMode.h
    src/ui/ImageUtils.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)

target_include_directories(test_widget PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)

target_link_libraries(test_widget PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_widget PRIVATE pdf_sig_runner)
    add_dependencies(test_widget pdf_sig_verifier)
endif()
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_widget PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()

# Pixel-level end-to-end test: real widget + real sandboxed worker + pdftoppm witness.
add_executable(test_redaction_rotation
    tests/ui/test_redaction_rotation.cpp
    src/ui/ColorMode.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)
target_include_directories(test_redaction_rotation PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(test_redaction_rotation PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_redaction_rotation PRIVATE pdf_sig_runner)
    add_dependencies(test_redaction_rotation pdf_sig_verifier)
endif()

# Page-origin correctness, converter round trips, and PDFium mapping oracle.
add_executable(test_page_geometry
    tests/ui/test_page_geometry.cpp
    tests/ui/test_page_geometry_cases.cpp
    src/ui/ColorMode.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)
target_include_directories(test_page_geometry PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(test_page_geometry PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_page_geometry PRIVATE pdf_sig_runner)
    add_dependencies(test_page_geometry pdf_sig_verifier)
endif()
add_dependencies(test_page_geometry pdf_worker)

# Persistent page crop/rotation geometry conversions.
add_executable(test_page_crop
    tests/ui/test_page_crop.cpp
)
target_include_directories(test_page_crop PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(test_page_crop PRIVATE Qt6::Core)

# End-to-end UI, real-worker, search alignment, conflicting state, and replay suite (BRIEF T53b)
add_executable(test_persistent_crop_rotation
    tests/ui/test_persistent_crop_rotation.cpp
    src/ui/ColorMode.h
    src/ui/ImageUtils.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)
target_include_directories(test_persistent_crop_rotation PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(test_persistent_crop_rotation PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_persistent_crop_rotation PRIVATE pdf_sig_runner)
    add_dependencies(test_persistent_crop_rotation pdf_sig_verifier)
endif()
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_persistent_crop_rotation PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()
add_dependencies(test_persistent_crop_rotation pdf_worker)

# Unit tests for the redaction save guards (never overwrite the source; atomic all-or-nothing write).
add_executable(test_redaction_file_safety
    tests/ui/test_redaction_file_safety.cpp
    src/ui/RedactionFileSafety.h
)
target_include_directories(test_redaction_file_safety PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_redaction_file_safety PRIVATE Qt6::Core)

# Page organization model + MainWindow seam + consent/busy/commit-safety tests.
add_executable(test_organize_pages
    tests/ui/test_organize_pages.cpp
    src/ui/ColorMode.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)
target_include_directories(test_organize_pages PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(test_organize_pages PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_organize_pages PRIVATE pdf_sig_runner)
    add_dependencies(test_organize_pages pdf_sig_verifier)
endif()
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_organize_pages PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()
add_dependencies(test_organize_pages pdf_worker)

# RFC Pass 0 Viewer Characterization Suite (BRIEF T24)
add_executable(test_viewer_characterization
    tests/ui/test_viewer_characterization.cpp
    src/ui/ColorMode.h
    src/ui/ImageUtils.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)
target_include_directories(test_viewer_characterization PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)
target_link_libraries(test_viewer_characterization PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_viewer_characterization PRIVATE pdf_sig_runner)
    add_dependencies(test_viewer_characterization pdf_sig_verifier)
endif()
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_viewer_characterization PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()
add_dependencies(test_viewer_characterization pdf_worker)

# Headless tests for the encrypted-PDF password prompt workflow.
add_executable(test_password_prompt
    test_password_prompt.cpp
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
)

target_include_directories(test_password_prompt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
)

target_link_libraries(test_password_prompt PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_engine
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(test_password_prompt PRIVATE pdf_sig_runner)
    add_dependencies(test_password_prompt pdf_sig_verifier)
endif()

# Unit test for worker IPC, lifecycle, and process isolation
add_executable(test_worker_ipc
    test_worker_ipc.cpp
)
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_worker_ipc PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()

target_include_directories(test_worker_ipc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(test_worker_ipc PRIVATE
    pdf_ipc
    Qt6::Core
    Qt6::Network
)

# IPC message deserialization fuzz test
add_executable(fuzz_ipc_messages
    tests/fuzz/fuzz_ipc_messages.cpp
)
target_include_directories(fuzz_ipc_messages PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(fuzz_ipc_messages PRIVATE
    pdf_ipc
    Qt6::Core
    Qt6::Network
)

# Redaction engine tests (need zlib for the independent inspector's inflate; skipped when absent)
find_package(ZLIB QUIET)
if(ZLIB_FOUND AND UNIX)
    add_executable(test_redaction tests/redaction/test_redaction.cpp tests/redaction/PdfInspector.h)
    target_link_libraries(test_redaction PRIVATE pdf_redact ZLIB::ZLIB)
    target_include_directories(test_redaction PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/redaction)
else()
    message(STATUS "zlib not found (or non-Unix): test_redaction is not built")
endif()

# Hostile AcroForm test suite (Threat T17)
add_executable(test_hostile_forms
    test_hostile_forms.cpp
)
target_include_directories(test_hostile_forms PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_hostile_forms PRIVATE
    pdf_engine
    pdf_ipc
    Qt6::Core
    Qt6::Network
)

# Signature structure unit, fixture, and property tests (Pure C++20, 0 Qt, 0 OpenSSL; T57)
add_executable(test_signature_structure
    tests/sig/test_signature_structure.cpp
)
target_link_libraries(test_signature_structure PRIVATE
    pdf_sig_structure
)

# Signature structure deterministic corpus-mutation fuzz harness (T57)
add_executable(fuzz_signature_structure
    tests/fuzz/fuzz_signature_structure.cpp
)
target_link_libraries(fuzz_signature_structure PRIVATE
    pdf_sig_structure
)

# Worker signature metadata engine & IPC test suite (T60)
add_executable(test_sig_metadata_ipc
    tests/sig/test_sig_metadata_ipc.cpp
)
if(ENABLE_TEST_HOOKS)
    target_compile_definitions(test_sig_metadata_ipc PRIVATE PDF_WORKER_TEST_HOOKS=1)
endif()
target_include_directories(test_sig_metadata_ipc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_sig_metadata_ipc PRIVATE
    pdf_engine
    pdf_ipc
    pdf_sig_structure
    Qt6::Core
    Qt6::Network
)
add_dependencies(test_sig_metadata_ipc pdf_worker)

if(UNIX)
    # Sandboxed signature verifier integration, fixture, hardening, sandbox, and timeout suite (T58)
    add_executable(test_sig_verifier
        tests/sig/test_sig_verifier.cpp
    )
    target_link_libraries(test_sig_verifier PRIVATE
        pdf_sig_runner
        pdf_sig_structure
        OpenSSL::Crypto
    )
    add_dependencies(test_sig_verifier pdf_sig_verifier)

    # Verifier binary wire frame parser deterministic fuzz harness (Pure C++20, 0 Qt, 0 OpenSSL; T58)
    add_executable(fuzz_sig_verifier_request
        tests/fuzz/fuzz_sig_verifier_request.cpp
    )
    target_link_libraries(fuzz_sig_verifier_request PRIVATE
        pdf_sig_structure
    )

    # Full CMS/DER OpenSSL verification path deterministic fuzz harness (0 Qt; T58)
    add_executable(fuzz_cms_verify
        tests/fuzz/fuzz_cms_verify.cpp
        src/sig/CmsVerifier.h
        src/sig/CmsVerifier.cpp
    )
    target_include_directories(fuzz_cms_verify PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sig
    )
    target_link_libraries(fuzz_cms_verify PRIVATE
        pdf_sig_structure
        OpenSSL::Crypto
    )

    # Developer JSON CLI driving structure library + DigestSession + sandboxed helper (not installed; T59)
    add_executable(sig_verify_tool
        tools/sig_verify_tool.cpp
    )
    target_link_libraries(sig_verify_tool PRIVATE
        pdf_sig_runner
        pdf_sig_structure
        OpenSSL::Crypto
    )
    add_dependencies(sig_verify_tool pdf_sig_verifier)

    # Off-thread signature orchestrator & PdfViewerWidget integration test suite (T61; Linux-only backend)
    add_executable(test_signature_orchestrator
        tests/ui/test_signature_orchestrator.cpp
        src/ui/ColorMode.h
        src/ui/ImageUtils.h
        src/ui/FreeTextLayout.h
        src/ui/FreeTextLayout.cpp
        src/ui/ViewerLayoutController.h
        src/ui/ViewerLayoutController.cpp
        src/ui/ViewerTileController.h
        src/ui/ViewerTileController.cpp
        src/ui/ViewerSelectionController.h
        src/ui/ViewerSelectionController.cpp
        src/ui/ViewerSearchController.h
        src/ui/ViewerSearchController.cpp
        src/ui/ViewerRedactionController.h
        src/ui/ViewerRedactionController.cpp
        src/ui/ViewerCropController.h
        src/ui/ViewerCropController.cpp
        src/ui/ViewerInkController.cpp
        src/ui/ViewerAnnotationBuilder.h
        src/ui/ViewerAnnotationBuilder.cpp
        src/ui/SignatureVerificationService.h
        src/ui/SignatureVerificationService.cpp
        src/ui/PdfViewerWidget.h
        src/ui/PdfViewerWidget.cpp
    )
    if(ENABLE_TEST_HOOKS)
        target_compile_definitions(test_signature_orchestrator PRIVATE PDF_WORKER_TEST_HOOKS=1)
    endif()
    target_include_directories(test_signature_orchestrator PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_signature_orchestrator PRIVATE
        Qt6::Widgets
        Qt6::PrintSupport
        pdf_ipc
        pdf_sig_structure
        pdf_sig_runner
    )
    add_dependencies(test_signature_orchestrator pdf_worker pdf_sig_verifier)

    # Visible Signatures panel, badge, MainWindow wiring & real-fixture E2E test suite (T62)
    add_executable(test_signature_panel
        tests/ui/test_signature_panel.cpp
        src/ui/ColorMode.h
        src/ui/ImageUtils.h
        src/ui/FindBar.h
        src/ui/FindBar.cpp
        src/ui/ThumbnailListWidget.h
        src/ui/ThumbnailListWidget.cpp
        src/ui/SearchResultsWidget.h
        src/ui/SearchResultsWidget.cpp
        src/ui/PageOrganizePlan.h
        src/ui/PageOrganizePlan.cpp
        src/ui/PageSplitPlan.h
        src/ui/PageSplitPlan.cpp
        src/ui/OrganizePagesDialog.h
        src/ui/OrganizePagesDialog.cpp
        src/ui/SplitPagesDialog.h
        src/ui/SplitPagesDialog.cpp
        src/ui/SecondaryDocumentProbe.h
        src/ui/SecondaryDocumentProbe.cpp
        src/ui/SignatureDisplaySanitizer.h
        src/ui/SignatureDisplaySanitizer.cpp
        src/ui/SignatureImpactAdvisor.h
        src/ui/SignatureImpactAdvisor.cpp
        src/ui/SignaturesPanelWidget.h
        src/ui/SignaturesPanelWidget.cpp
        src/ui/MainWindow.h
        src/ui/MainWindow.cpp
        src/ui/FreeTextLayout.h
        src/ui/FreeTextLayout.cpp
        src/ui/ViewerLayoutController.h
        src/ui/ViewerLayoutController.cpp
        src/ui/ViewerTileController.h
        src/ui/ViewerTileController.cpp
        src/ui/ViewerSelectionController.h
        src/ui/ViewerSelectionController.cpp
        src/ui/ViewerSearchController.h
        src/ui/ViewerSearchController.cpp
        src/ui/ViewerRedactionController.h
        src/ui/ViewerRedactionController.cpp
        src/ui/ViewerCropController.h
        src/ui/ViewerCropController.cpp
        src/ui/ViewerInkController.cpp
        src/ui/ViewerAnnotationBuilder.h
        src/ui/ViewerAnnotationBuilder.cpp
        src/ui/SignatureVerificationService.h
        src/ui/SignatureVerificationService.cpp
        src/ui/PdfViewerWidget.h
        src/ui/PdfViewerWidget.cpp
    )
    if(ENABLE_TEST_HOOKS)
        target_compile_definitions(test_signature_panel PRIVATE PDF_WORKER_TEST_HOOKS=1)
    endif()
    target_include_directories(test_signature_panel PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_signature_panel PRIVATE
        Qt6::Widgets
        Qt6::PrintSupport
        pdf_ipc
        pdf_sig_structure
        pdf_sig_runner
    )
    add_dependencies(test_signature_panel pdf_worker pdf_sig_verifier)

    # Status-aware signature-impact warning flows, hostile text isolation, and metadata-without-verification suite (T63)
    add_executable(test_signature_impact_flows
        tests/ui/test_signature_impact_flows.cpp
        src/ui/ColorMode.h
        src/ui/ImageUtils.h
        src/ui/FindBar.h
        src/ui/FindBar.cpp
        src/ui/ThumbnailListWidget.h
        src/ui/ThumbnailListWidget.cpp
        src/ui/SearchResultsWidget.h
        src/ui/SearchResultsWidget.cpp
        src/ui/PageOrganizePlan.h
        src/ui/PageOrganizePlan.cpp
        src/ui/PageSplitPlan.h
        src/ui/PageSplitPlan.cpp
        src/ui/OrganizePagesDialog.h
        src/ui/OrganizePagesDialog.cpp
        src/ui/SplitPagesDialog.h
        src/ui/SplitPagesDialog.cpp
        src/ui/SecondaryDocumentProbe.h
        src/ui/SecondaryDocumentProbe.cpp
        src/ui/SignatureDisplaySanitizer.h
        src/ui/SignatureDisplaySanitizer.cpp
        src/ui/SignatureImpactAdvisor.h
        src/ui/SignatureImpactAdvisor.cpp
        src/ui/SignaturesPanelWidget.h
        src/ui/SignaturesPanelWidget.cpp
        src/ui/MainWindow.h
        src/ui/MainWindow.cpp
        src/ui/FreeTextLayout.h
        src/ui/FreeTextLayout.cpp
        src/ui/ViewerLayoutController.h
        src/ui/ViewerLayoutController.cpp
        src/ui/ViewerTileController.h
        src/ui/ViewerTileController.cpp
        src/ui/ViewerSelectionController.h
        src/ui/ViewerSelectionController.cpp
        src/ui/ViewerSearchController.h
        src/ui/ViewerSearchController.cpp
        src/ui/ViewerRedactionController.h
        src/ui/ViewerRedactionController.cpp
        src/ui/ViewerCropController.h
        src/ui/ViewerCropController.cpp
        src/ui/ViewerInkController.cpp
        src/ui/ViewerAnnotationBuilder.h
        src/ui/ViewerAnnotationBuilder.cpp
        src/ui/SignatureVerificationService.h
        src/ui/SignatureVerificationService.cpp
        src/ui/PdfViewerWidget.h
        src/ui/PdfViewerWidget.cpp
    )
    if(ENABLE_TEST_HOOKS)
        target_compile_definitions(test_signature_impact_flows PRIVATE PDF_WORKER_TEST_HOOKS=1)
    endif()
    target_include_directories(test_signature_impact_flows PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_signature_impact_flows PRIVATE
        Qt6::Widgets
        Qt6::PrintSupport
        pdf_ipc
        pdf_sig_structure
        pdf_sig_runner
    )
    add_dependencies(test_signature_impact_flows pdf_worker pdf_sig_verifier)
endif()

# Pure Qt-free, OpenSSL-free, PDFium-free display sanitizer & RFC 2253 test suite (T62)
add_executable(test_signature_sanitizer
    tests/ui/test_signature_sanitizer.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
)
target_include_directories(test_signature_sanitizer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Pure Qt-free, OpenSSL-free, PDFium-free signature-impact advisor matrix suite (T63)
add_executable(test_signature_impact_advisor
    tests/ui/test_signature_impact_advisor.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
)
target_include_directories(test_signature_impact_advisor PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# CTest registration
enable_testing()
add_test(
    NAME HostileFormTestSuite
    COMMAND test_hostile_forms "$<TARGET_FILE:pdf_worker>" "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)
set_tests_properties(HostileFormTestSuite PROPERTIES RUN_SERIAL TRUE)

# Hostile AcroForm fixture determinism drift check (Threat T17)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    add_test(
        NAME HostileFormFixtureDeterminismTest
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fixture_determinism.py" "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    # Automated external-engine compatibility test (qpdf, poppler, mupdf)
    add_test(
        NAME ExternalEngineCompatTest
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_output_compat.py"
                "${CMAKE_CURRENT_SOURCE_DIR}" "$<TARGET_FILE:test_render>"
                "${CMAKE_BINARY_DIR}/compat_outputs"
                "${CMAKE_BINARY_DIR}/compat_work"
    )
endif()



add_test(
    NAME EngineRenderTestSuite
    COMMAND test_render "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)

add_test(
    NAME DocumentLayoutTestSuite
    COMMAND test_layout
)

add_test(
    NAME TileCacheTestSuite
    COMMAND test_tile_cache
)

add_test(
    NAME ViewportWidgetTestSuite
    COMMAND test_widget "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/redaction/signed.pdf"
)

add_test(
    NAME PasswordPromptTestSuite
    COMMAND test_password_prompt
        "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/encrypted.pdf"
)

add_test(
    NAME ViewerCharacterizationTestSuite
    COMMAND test_viewer_characterization "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)

add_test(
    NAME RedactionRotationTestSuite
    COMMAND test_redaction_rotation "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)
add_test(
    NAME PageGeometryTestSuite
    COMMAND test_page_geometry
)
add_test(
    NAME PageCropTestSuite
    COMMAND test_page_crop
)
add_test(
    NAME PersistentCropRotationTestSuite
    COMMAND test_persistent_crop_rotation "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)
add_test(
    NAME RedactionFileSafetyTestSuite
    COMMAND test_redaction_file_safety
)
add_test(
    NAME OrganizePagesTestSuite
    COMMAND test_organize_pages "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)
add_test(
    NAME WorkerIpcTestSuite
    COMMAND test_worker_ipc "$<TARGET_FILE:pdf_worker>" "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)

if(TARGET test_redaction)
    add_test(
        NAME RedactionTestSuite
        COMMAND test_redaction "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/redaction"
    )
endif()

add_test(
    NAME IpcFuzzTestSuite
    COMMAND fuzz_ipc_messages
)

add_test(
    NAME SignatureStructureTestSuite
    COMMAND test_signature_structure "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
)

add_test(
    NAME SignatureStructureFuzzTestSuite
    COMMAND fuzz_signature_structure "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
)

add_test(
    NAME SignatureMetadataIpcTestSuite
    COMMAND test_sig_metadata_ipc
            "$<TARGET_FILE:pdf_worker>"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
            "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
)

if(UNIX)
    add_test(
        NAME SigVerifierTestSuite
        COMMAND test_sig_verifier "$<TARGET_FILE:pdf_sig_verifier>" "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
    )
    add_test(
        NAME SigVerifierRequestFuzzTestSuite
        COMMAND fuzz_sig_verifier_request
    )
    add_test(
        NAME CmsVerifyFuzzTestSuite
        COMMAND fuzz_cms_verify "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
    )
    if(Python3_FOUND)
        add_test(
            NAME SignatureOracleTestSuite
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_signature_oracle.py"
                    "$<TARGET_FILE:sig_verify_tool>"
                    "$<TARGET_FILE:pdf_sig_verifier>"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
        )
    endif()
    add_test(
        NAME SignatureOrchestratorTestSuite
        COMMAND test_signature_orchestrator
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
                "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/encrypted.pdf"
    )
    add_test(
        NAME SignaturePanelTestSuite
        COMMAND test_signature_panel
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
                "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
    )
    add_test(
        NAME SignatureImpactFlowsTestSuite
        COMMAND test_signature_impact_flows
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signatures"
                "${CMAKE_CURRENT_SOURCE_DIR}/sample.pdf"
    )
endif()

add_test(
    NAME SignatureDisplaySanitizerTestSuite
    COMMAND test_signature_sanitizer
)

add_test(
    NAME SignatureImpactAdvisorTestSuite
    COMMAND test_signature_impact_advisor
)

if(WIN32)
    get_filename_component(COMPILER_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(QT_BIN_DIR "${Qt6Core_DIR}/../../../bin" ABSOLUTE)
    get_filename_component(QT_PLUGIN_DIR "${Qt6Core_DIR}/../../../plugins" ABSOLUTE)
    set_tests_properties(EngineRenderTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    # test_layout and test_tile_cache have 0 external runtime dependencies, but compiler bin prepend is safe
    set_tests_properties(DocumentLayoutTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(TileCacheTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(ViewportWidgetTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(PasswordPromptTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(ViewerCharacterizationTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(RedactionRotationTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(PageGeometryTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(PersistentCropRotationTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(RedactionFileSafetyTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(WorkerIpcTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(HostileFormTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(IpcFuzzTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(SignatureStructureTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(SignatureStructureFuzzTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(SignatureMetadataIpcTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIR};PATH=path_list_prepend:${COMPILER_BIN_DIR};QT_PLUGIN_PATH=set:${QT_PLUGIN_DIR};QT_QPA_PLATFORM=set:offscreen"
    )
    set_tests_properties(SignatureDisplaySanitizerTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
    set_tests_properties(SignatureImpactAdvisorTestSuite PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${COMPILER_BIN_DIR}"
    )
endif()

# Scoped workaround specifically for Windows MinGW GCC >= 15 toolchain (CWG 2387 bug in Qt 6.7.2 qcomparehelpers.h)
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "15.0")
    target_link_options(pdf-reader PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_render PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_widget PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_password_prompt PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(pdf_worker PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_worker_ipc PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_hostile_forms PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(fuzz_ipc_messages PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_redaction_rotation PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_page_geometry PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_viewer_characterization PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(test_sig_metadata_ipc PRIVATE -Wl,--allow-multiple-definition)
    target_link_options(capture_screenshots PRIVATE -Wl,--allow-multiple-definition)
endif()

# Deployment & RPATH handling
if(WIN32)
    add_custom_command(TARGET test_render POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_render>"
        COMMENT "Deploying pdfium.dll next to test_render"
    )
    add_custom_command(TARGET test_widget POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_widget>"
        COMMENT "Deploying pdfium.dll next to test_widget"
    )
    add_custom_command(TARGET test_password_prompt POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_password_prompt>"
        COMMENT "Deploying pdfium.dll next to test_password_prompt"
    )
    add_custom_command(TARGET test_viewer_characterization POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_viewer_characterization>"
        COMMENT "Deploying pdfium.dll next to test_viewer_characterization"
    )
    add_custom_command(TARGET test_redaction_rotation POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_redaction_rotation>"
        COMMENT "Deploying pdfium.dll next to test_redaction_rotation"
    )
    add_custom_command(TARGET test_page_geometry POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_page_geometry>"
        COMMENT "Deploying pdfium.dll next to test_page_geometry"
    )
    add_custom_command(TARGET pdf_worker POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:pdf_worker>"
        COMMENT "Deploying pdfium.dll next to pdf_worker"
    )
    add_custom_command(TARGET test_sig_metadata_ipc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${pdfium_binaries_SOURCE_DIR}/bin/pdfium.dll"
            "$<TARGET_FILE_DIR:test_sig_metadata_ipc>"
        COMMENT "Deploying pdfium.dll next to test_sig_metadata_ipc"
    )
elseif(UNIX AND NOT APPLE)
    set_target_properties(test_render PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_widget PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_password_prompt PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_viewer_characterization PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_redaction_rotation PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_page_geometry PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(pdf_worker PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
    set_target_properties(test_sig_metadata_ipc PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        INSTALL_RPATH "$ORIGIN/../lib"
    )
endif()

# Developer spike tool (not part of product install or CTest)
add_executable(page_ops_spike EXCLUDE_FROM_ALL tests/spikes/page_ops_spike.cpp)
target_link_libraries(page_ops_spike PRIVATE pdfium)
if(UNIX AND NOT APPLE)
    set_target_properties(page_ops_spike PROPERTIES
        BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
    )
endif()

# Developer signature verification spike (T56; not part of product install or CTest)
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
    add_executable(sig_verify_spike EXCLUDE_FROM_ALL tests/spikes/sig_verify_spike.cpp)
    target_link_libraries(sig_verify_spike PRIVATE pdfium OpenSSL::Crypto)
    if(UNIX AND NOT APPLE)
        set_target_properties(sig_verify_spike PROPERTIES
            BUILD_RPATH "${pdfium_binaries_SOURCE_DIR}/lib"
        )
    endif()
endif()

# Developer offscreen screenshot generator (not part of product install or CTest)
add_executable(capture_screenshots EXCLUDE_FROM_ALL
    tests/tools/capture_screenshots.cpp
    src/ui/ColorMode.h
    src/ui/ImageUtils.h
    src/ui/FindBar.h
    src/ui/FindBar.cpp
    src/ui/ThumbnailListWidget.h
    src/ui/ThumbnailListWidget.cpp
    src/ui/SearchResultsWidget.h
    src/ui/SearchResultsWidget.cpp
    src/ui/PdfViewerWidget.h
    src/ui/FreeTextLayout.h
    src/ui/FreeTextLayout.cpp
    src/ui/ViewerLayoutController.h
    src/ui/ViewerLayoutController.cpp
    src/ui/ViewerTileController.h
    src/ui/ViewerTileController.cpp
    src/ui/ViewerSelectionController.h
    src/ui/ViewerSelectionController.cpp
    src/ui/ViewerSearchController.h
    src/ui/ViewerSearchController.cpp
    src/ui/ViewerRedactionController.h
    src/ui/ViewerRedactionController.cpp
    src/ui/ViewerCropController.h
    src/ui/ViewerCropController.cpp
    src/ui/ViewerInkController.cpp
    src/ui/ViewerAnnotationBuilder.h
    src/ui/ViewerAnnotationBuilder.cpp
    src/ui/SignatureVerificationService.h
    src/ui/SignatureVerificationService.cpp
    src/ui/PdfViewerWidget.cpp
    src/ui/PageOrganizePlan.h
    src/ui/PageOrganizePlan.cpp
    src/ui/PageSplitPlan.h
    src/ui/PageSplitPlan.cpp
    src/ui/OrganizePagesDialog.h
    src/ui/OrganizePagesDialog.cpp
    src/ui/SplitPagesDialog.h
    src/ui/SplitPagesDialog.cpp
    src/ui/SecondaryDocumentProbe.h
    src/ui/SecondaryDocumentProbe.cpp
    src/ui/SignatureDisplaySanitizer.h
    src/ui/SignatureDisplaySanitizer.cpp
    src/ui/SignatureImpactAdvisor.h
    src/ui/SignatureImpactAdvisor.cpp
    src/ui/SignaturesPanelWidget.h
    src/ui/SignaturesPanelWidget.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
)
target_include_directories(capture_screenshots PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(capture_screenshots PRIVATE
    Qt6::Widgets
    Qt6::PrintSupport
    pdf_ipc
    pdf_sig_structure
)
if(UNIX)
    target_link_libraries(capture_screenshots PRIVATE pdf_sig_runner)
    add_dependencies(capture_screenshots pdf_sig_verifier)
endif()
add_dependencies(capture_screenshots pdf_worker)

# Installation & Packaging
install(TARGETS pdf-reader pdf_worker
    RUNTIME DESTINATION bin
)
if(UNIX)
    install(TARGETS pdf_sig_verifier
        RUNTIME DESTINATION bin
    )
endif()
install(FILES LICENSE THIRD_PARTY_NOTICES.md
    DESTINATION share/licenses/org.greenware.PDFReader
)
if(EXISTS "${pdfium_binaries_SOURCE_DIR}/licenses")
    install(DIRECTORY "${pdfium_binaries_SOURCE_DIR}/licenses/"
        DESTINATION share/licenses/org.greenware.PDFReader/pdfium
    )
endif()
if(UNIX AND NOT APPLE)
    install(FILES resources/org.greenware.PDFReader.desktop
        DESTINATION share/applications
        OPTIONAL
    )
    install(FILES resources/org.greenware.PDFReader.metainfo.xml
        DESTINATION share/metainfo
        OPTIONAL
    )
    install(FILES resources/org.greenware.PDFReader.svg
        DESTINATION share/icons/hicolor/scalable/apps
        OPTIONAL
    )
    if(EXISTS "${pdfium_binaries_SOURCE_DIR}/lib/libpdfium.so")
        install(FILES "${pdfium_binaries_SOURCE_DIR}/lib/libpdfium.so"
            DESTINATION lib
        )
    endif()
    if(INSTALL_SANDBOX_SELFTEST)
        # scripts/test_flatpak_sandbox.sh --test-runtime runs these inside the sandbox. Never enabled in shipping manifests.
        message(WARNING "INSTALL_SANDBOX_SELFTEST=ON: the test binary will be installed. Do not ship this build.")
        # Next to pdf_worker: WorkerClient looks for the worker in QCoreApplication::applicationDirPath().
        install(TARGETS test_worker_ipc RUNTIME DESTINATION bin)
        install(FILES sample.pdf
                      tests/fixtures/unicode_embedded.pdf
                      tests/fixtures/unicode_system_font.pdf
                DESTINATION share/pdf-reader/selftest)
    endif()
endif()
