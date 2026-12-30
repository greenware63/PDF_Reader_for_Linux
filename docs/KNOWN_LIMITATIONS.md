# Known limitations

This page lists behaviour that users of real-world documents will notice. Each item is deliberate or
deferred, not an undiscovered bug.

## Forms (AcroForm) and JavaScript

| Capability | Status |
|---|---|
| Show stored form-field values and check marks | **Supported** (drawn by PDFium's form-fill environment) |
| Edit / fill in text fields, checkboxes, radio buttons, combo and list boxes | **Partial** (in-place Qt editors, Tab navigation, undo/redo; failed appearance generation rolls the edit back, see below) |
| Export flattened PDF | **Partial** (burns saved form appearances into static page graphics; JavaScript/XFA-dependent fields remain unsupported) |
| PDF JavaScript (calculation, validation, formatting, show/hide) | **Never runs** (no JavaScript engine is built in, by design: threat model T1/T2) |
| XFA forms ("dynamic" forms, common in some government and bank PDFs) | **Not supported** |
| Pushbuttons, ResetForm, form submission, URL/launch actions | **Inert / Not supported** (never executed) |
| Calculated / derived fields | **Not recomputed** (no JavaScript engine) |

### Form Field Appearance Generation

- **Explicit appearances**: Text edits are saved with a verified normal `/AP`; PDFium regenerates standard Latin, multiline, and comb appearances. Editable combos and PDFium readback failures use a minimal single-line fallback only for printable ASCII. If a valid appearance cannot be read back or built, the edit is rolled back instead of saving a value that may appear blank.
- **`/NeedAppearances`**: The pinned PDFium public API can set annotation appearances but does not expose a way to mutate the catalog's AcroForm `/NeedAppearances` entry. The viewer therefore does not rely on that flag; the explicit `/AP` is required. The flag may remain false.
- **Password fields**: Password-type text fields (`Ff` bit 14) are not editable through the engine or viewer. This is the combined behavior from task T20-A/T20-B; task T20-B does not apply any appearance or value edit to them.
- **External viewers**: Automated Poppler and MuPDF checks cover saved appearances, flattened text, and widget-region ink. Manual compatibility with Adobe Acrobat, Foxit, and Okular remains unverified.

### Form Editing & Navigation

- **Editable field types**:
  - Single-line text fields (`QLineEdit`) and multi-line text fields (`QPlainTextEdit`); password-type fields are rejected rather than edited.
  - Checkboxes and radio button groups: toggled directly on click or keyboard activation. Radio buttons in a group share mutual exclusion.
  - Dropdown combo boxes and editable combo boxes with custom typed text.
  - List boxes with single selection or multi-selection (`ExtendedSelection`).
- **Keyboard navigation**: Tab and Shift+Tab navigate forward and backward in document order through navigable fields across pages, scrolling the target field into view and activating its in-place editor. Escape cancels an active editor; Enter commits combo/list choices.
- **Undo / Redo and Crash Resilience**: Form mutations participate directly in the UI-owned `EditLog`. Undo (`QKeySequence::Undo`, typically `Ctrl+Z`) and Redo (`QKeySequence::Redo`, platform-dependent, e.g. `Ctrl+Y` or `Ctrl+Shift+Z`) revert field values, toggle states, choices, and their associated appearance streams. If the isolated worker crashes, the UI restarts it and replays the edit log automatically.
- **Flatten & Export**: "Export Flattened PDF..." burns all annotations and interactive form fields into static page contents (`FPDFPage_Flatten`) and strips interactive form structures (`/Annots`). Flattened export is strictly non-destructive: pages are imported into an isolated temporary document, so the user's active document and in-memory form edits remain interactive.

### Non-Latin and Persian Values

- For Persian, Arabic, and other non-Latin text values where standard PDF built-in fonts lack glyph coverage or HarfBuzz shaping, the viewer lays the text out with Qt and synthesizes custom vector appearance streams (`/AP`) directly on the field widget annotation. The text is shaped and joined (including Persian letters like گ and ی). For single-line fields whose right-to-left text is narrower than the field, the layout is right-aligned.
- **Direct engine callers**: In Latin text mode, direct engine callers reject text that PDFium cannot verify or build a minimal fallback for, including characters above U+00FF such as euro signs, curly quotes, dashes, ellipsis, and trademark symbols when no glyph outlines are supplied. The viewer supplies glyph outlines for non-Latin and unsupported-coverage text.
- Password text fields (`Ff` bit 14) are not editable through the engine or viewer. They do not receive value glyph outlines or synthesized visible appearance streams; their stored `/V` behavior is unchanged in this release.
- Vector appearance generation and the field edit are refused if the widget is 4 pt or less in width or height, if the text requires more than 250,000 vector outline elements (`kMaxTextOutlineElements`), or if any character cannot be drawn by any installed system font.
- The raw Unicode text value is simultaneously stored in the field's `/V` entry.
- External viewers: third-party readers like Poppler and MuPDF render the synthesized vector appearance identically without requiring embedded fonts. However, if another PDF editor modifies the field value, it may rebuild the appearance from standard PDF fonts (e.g., Helvetica) and drop non-Latin glyphs. Compatibility with Adobe Acrobat, Foxit, and Okular is currently **untested**.

### Ingestion Caps & Limits

To prevent memory exhaustion and denial-of-service from malformed or hostile PDFs (threat model T1/T2):
- **Fields per page**: At most 1,000 form fields are enumerated per page.
- **Options per choice field**: At most 1,000 choices are loaded for a combo box or list box.
- **Value length cap**: A value already stored in the file that is longer than 32,768 UTF-16 code units (64 KiB wire bytes) is enumerated clipped to 32,768 units and causes the page's field list to be flagged as `truncated`. Typing or setting a value exceeding 32,768 code units via the UI or API is rejected.
- **Field names and option labels**: Capped at 1,024 characters each.
- **Field hierarchy nesting**: PDFium resolves inherited fully-qualified field names up to 31 nesting levels; deeper hierarchies return an unknown/empty name.
- **IPC response budget**: The worker's serialized per-page form field response is strictly capped at 16 MiB. If the field count or byte budget is exceeded, the worker truncates the list safely, sets `truncated = true`, and preserves worker session integrity without crashing.

### What Never Runs

- **JavaScript**: No JavaScript engine is embedded. Form validation, derived calculations, formatting scripts, and visibility toggling never execute. Forms that rely on JavaScript to calculate totals, fill dates, or enable sections will show only the values stored in the file or remain inert.
- **XFA**: Pure dynamic XFA forms are not supported and render only the static fallback page.
- **Pushbuttons and Actions**: Pushbuttons and `ResetForm` actions do not submit data, trigger network requests, or reset fields. SubmitForm and URL actions are blocked.

### Incremental Save and Byte Persistence

- When saving a modified form, the viewer uses PDF incremental updates (`FPDF_INCREMENTAL`) by default to preserve original file bytes and byte-prefix intact.
- **Old field values remain in the saved file bytes**: Just like deleted annotations, an incremental update appends a new revision to the end of the file. The original objects and their prior field values remain in the preceding byte stream.
- **Privacy notice**: Do not rely on editing form fields or replacing sensitive text (passwords, identity numbers, financial information) to sanitize a document before sharing. Older revisions remain intact in earlier file bytes. Exporting a flattened PDF creates a brand-new document without incremental revision history, purging superseded prior values; however, any active (un-cleared) field values are permanently baked into visible page content. To permanently eliminate sensitive text from a document, use the pixel redaction engine.

## Annotations

### Page Geometry

- Pages with non-zero MediaBox or visible-box origins are supported for annotation placement,
  form interaction, text selection, and search highlighting. Annotation and edit-log coordinates
  remain in PDF user space, so later changes to the visible box do not rewrite stored positions.
- If an individual page has invalid, non-finite, or unreasonable box geometry, the document still
  opens; that page uses a bounded placeholder size and displays a page-error placeholder while other
  valid pages remain available.
- Persistent single-page rotation (CW/CCW) and crop operate on one page at a time and save incrementally (`FPDF_INCREMENTAL`). View menu rotation remains display-only.
- **Cropping changes the visible box only**: setting a `/CropBox` does not remove or redact text, images, vector paths, or annotations outside the crop rectangle; hidden content remains in the PDF file bytes (use Burn-in Redaction to purge sensitive content).
- **Undo of crop on uncropped pages**: `EditLog` records whether a page initially had an explicit or differing `/CropBox`; undoing the first crop on a page with no explicit crop restores `/CropBox` equal to `/MediaBox` via `ResetCrop` (`FPDFPage_SetCropBox`) rather than deleting the `/CropBox` entry. Inherited `/Rotate` overridden to `0` writes an explicit `/Rotate 0` value so the override persists across incremental save and reopen.
- Newly added file attachments currently have no generated appearance stream and may not be visible
  on the page, although their attachment data and annotation geometry are saved.

| Capability | Status |
|---|---|
| Sticky notes, text markup, rectangles, circles, freehand ink: add, undo/redo, save | **Supported** |
| Text boxes (`/FreeText`) in any script the installed fonts cover, with line breaks and wrapping | **Supported**, with the limits below |
| Editing a text box after it was added (its text, font, size or colour) | **Not yet** (delete it and add a new one) |
| Choosing the font, size or colour of a new text box | **Not yet** (12 pt, black, no frame) |
| Purging a deleted annotation's data from the saved file | **Not supported** (see below) |

Text boxes:

- The viewer lays the text out itself and stores it in the file as vector shapes cut from the fonts installed on
  the computer that creates the box. It therefore looks the same everywhere (checked in Poppler and MuPDF with
  Latin, Persian, mixed-direction, multi-line and wrapped text), and Persian and Arabic text is shaped and
  right-aligned. The text itself is also kept in the annotation's `/Contents`.
- Because the text is drawn as shapes it cannot be selected or searched on the page. An application that edits
  the box may rebuild its appearance from the stored default font (Helvetica) and lose non-Latin text there;
  Okular, Foxit and Acrobat have not been tested.
- A character that no installed font can draw as an outline (a colour emoji, a script with no font installed) is
  refused with a message that points to sticky notes, which keep any text. A text that is too long for a text box
  is refused the same way.
- Deleting a text box that came from another application and then undoing the deletion lays its text out again
  with this viewer's font, so its look can change. If one of its characters cannot be drawn by any installed
  font, the deletion cannot be undone (a message says so and the box stays deleted until the file is reopened
  without saving).

Selecting and deleting:

- An unfilled rectangle or circle is selected by its outline, not by the empty space inside it, so a shape drawn
  around a note does not hide the note. A filled shape is selected anywhere inside it; whether it is filled is
  read from what its appearance draws.
- An annotation that has no `/NM` name in its file can be seen and hovered but not deleted.
- Deleting an annotation removes it from the page, but **not its data from the file**: the saved file still holds
  the old objects. A deleted sticky note's text was still found in the bytes of the saved file, although no
  annotation referred to it any more. Do not rely on deleting an annotation to remove sensitive text from a file
  you are going to share.

## Redaction

See [REDACTION.md](REDACTION.md): output is rasterised, existing signatures are invalidated.

- Opening another document in the same tab discards staged redaction marks without a confirmation prompt.

## Page Organization

- **Imported page thumbnails**: Imported pages use a labelled placeholder in the Organize dialog; the active worker holds only the open primary document and does not render secondary thumbnails.
- **Secondary source restrictions**: Up to 8 secondary PDFs may be used, each at most 128 MiB and 256 MiB total. Encrypted secondary PDFs and imported pages containing interactive form widgets are refused. Imported bookmarks, page labels, and forms are not carried over; the dialog reports dropped catalog entries.
- **Secondary file handling**: The UI probes selected PDFs with a short-lived worker and opens secondary descriptors read-only at submit time. It verifies regular files and applies size limits before sending descriptors to the worker.
- **Split pages**: `File > Split PDF…` supports explicit ranges and every-N pages, with a maximum of 500 outputs. Publishing first tries a no-replace hard link, then falls back only for unsupported-link errors to a chunked, fsynced copy created with exclusive/no-follow flags. Existing targets are refused, and a failed copy or later part removes files created by this run. Each part is a separate organize request, so the source is reopened for each part; encrypted-source consent produces unencrypted outputs, and encryption is not preserved per part.

- **Page labels**: `/PageLabels` are index-based in PDF and are not remapped when pages are deleted or reordered.
- **Dangling bookmarks and links**: Outlines and `/Link` annotations pointing to deleted pages are reported by count (`danglingOutlineCount`, `danglingLinkCount`), not pruned.
- **Orphan form fields**: Deleting a page containing `/AcroForm` widgets removes the page from `/Pages` but leaves orphan references in `/AcroForm /Fields`.
- **Structure tree**: Tagged PDF structure (`/StructTreeRoot`) is not maintained across structural page operations.
- **Streamed sources**: Documents exceeding the descriptor streaming threshold (`> 512 MiB`) are unsupported by `organizePages` in Slice 1a (`StreamedSourceUnsupported`).
- **Encrypted sources (`allowDecrypt`)**: Exporting an encrypted document with `allowDecrypt` imports the reorganized pages into a fresh unencrypted document via `FPDF_ImportPagesByIndex`, which drops bookmarks (`/Outlines`), `/PageLabels`, named destinations, and the `/AcroForm` catalog dictionary (leaving page `/Widget` annotations without `/AcroForm`), and `danglingOutlineCount` / `danglingLinkCount` do not capture those dropped catalog entries.
- **Cross-document secondary catalogs and forms**: Imported secondary pages drop their source bookmarks (`/Outlines`), `/PageLabels`, named destinations, and `/AcroForm` (`secondaryCatalogDropped` is set when any contributing secondary contains outlines, page labels, or named destinations). Importing any secondary page containing `/Widget` annotations is refused (`WidgetPagesUnsupported`), whereas primary pages kept in place retain theirs.
- **Unique source pages and unencrypted secondaries**: Every `(sourceId, sourceIndex)` pair must be unique (duplicate pages within one output are rejected as `InvalidSpec`), at most 8 secondary sources (`kMaxSecondarySources`) and 10,000 total pages (`kMaxOrganizedPages`) are allowed, secondary PDF descriptors are capped at 128 MiB each (`kMaxSecondaryFileBytes`) and 256 MiB in total (`kMaxTotalSecondaryBytes`) over IPC (`SecondaryTooLarge` on limit overflow or growth between `fstat` and `pread`), and encrypted secondary sources cannot take passwords (`SecondaryEncrypted`).
- **No live in-tab page editing or mid-operation cancel**: Insert and merge are available from `Organize Pages...`; split is available from `File > Split PDF…`. Structural operations require a clean edit log and keep window/tab closing disabled while worker requests run. Mid-operation cancellation remains pending.

## Digital Signatures

Offline digital signature verification Slice 1 is complete (see [SIGNATURE_VERIFICATION_RFC.md](SIGNATURE_VERIFICATION_RFC.md); Slices 1a-i through 1b-iv covering the pure structure library, hardened sandboxed `pdf_sig_verifier` helper, oracle cross-checks, real-world producer corpus, dual-OpenSSL Flatpak verification, `CannotVerify` vs. `Invalid` vocabulary split, CA bundle discovery, worker metadata IPC, open-descriptor off-thread orchestrator, display sanitizer, visible Signatures panel and status-bar badge, and status-aware signature-impact warnings across save, organize, split, export flattened, crop, rotate, and redaction flows; Slice 2 items remain deferred). Offline technical check only: revocation (CRL/OCSP) is not checked, and this viewer does not perform legally certified or qualified signature validation. Structural, cryptographic, lifecycle, and isolation limits enforced by the library, worker metadata call, orchestrator, UI display sanitizer, impact advisor, and helper:

- **Unverifiable vs. Invalid (`CannotVerify` vs. red `Invalid`)**: Red `"Signature invalid"` is reserved strictly for provably broken signatures (digest mismatch, signature failure, ByteRange wrapping mismatch, truly malformed/truncated CMS or zero-tag `0x00`/`0x20` padding, missing/wrong signed `content-type`, zero or multiple `SignerInfo`s, or a cryptographically broken certificate signature `CertSignatureInvalid`). Non-cryptographic certificate policy/chain failures (`InvalidKeyUsage` and `ChainError` such as chain depth `> 10` or CA constraint issues) report amber `"Signature intact, with warnings"` alongside unknown issuer, self-signed, expired, not-yet-valid, and weak-chain warnings. Signatures that this viewer cannot judge are reported under the neutral `"Signature cannot be verified"` (`CannotVerify`) state with explicit per-reason wording stating that **this does not mean the signature is invalid**:
  - **Unsupported encoding (`UnsupportedEncoding`)**: *"Signature uses an unsupported encoding (non-DER / BER) that this viewer cannot verify — this does not mean the signature is invalid."* Covers valid BER encodings refused by the strict DER pre-parse scanner: **BER indefinite lengths** (`0x80`, including **BouncyCastle's default `CMSSignedData.getEncoded()`** used by some Java/PDFBox signers unless `"DER"` is requested; BER indefinite-length support is planned for Slice 2), **non-minimal definite lengths** (`81 05` or leading `0x00` length octets), and **non-minimal high-tag-number encodings** (`1F 1E` or leading `0x80` continuation octets).
  - **Unsupported cryptographic algorithm (`UnsupportedAlgorithm`)**: *"Signature uses an unsupported cryptographic algorithm that this viewer cannot verify — this does not mean the signature is invalid."* Covers unsupported digest OIDs, unsupported key algorithms (such as DSA), and unsupported elliptic curves (such as ECDSA P-521).
  - **Legacy CMS without signed attributes (`UnsupportedLegacyCms`)**: *"Signature uses a legacy CMS format without signed attributes that this viewer cannot verify — this does not mean the signature is invalid."* Detached CMS blobs lacking `signedAttrs` are refused so `pdf_sig_verifier` never receives raw document bytes.
  - **Unsupported signature format (`UnsupportedSubFilter`)**: *"Signature uses an unsupported signature format (SubFilter) that this viewer cannot verify — this does not mean the signature is invalid."* Covers non-detached subfilters such as `adbe.x509.rsa_sha1` or standalone `ETSI.RFC3161` `DocTimeStamp` (deferred to Slice 2).
  - **Weak MD5 digest (`WeakAlgorithm`)**: *"Signature uses a weak algorithm (MD5) that this viewer does not verify — this does not mean the signature is invalid."* The UI does not compute MD5 ByteRange digests, so integrity cannot be judged.
  - **Document changed on disk (`DocumentChangedOnDisk`)**: *"Document changed on disk — signatures cannot be verified; reopen the document to verify (this does not mean the signature is invalid)."* Nothing was verified because the file changed after opening.
- **Strict malformed CMS checks (red `Invalid`)**: Universal tag `0x00`/`0x20` (`InvalidZeroTag`, catching zero-padded truncated CMS payloads), ASN.1 nesting depth `> 32`, length overflow, truncation, trailing garbage after the root DER element, zero or multiple `SignerInfo` entries (`InvalidSignerInfoCount`), and missing or non-`id-data` signed `content-type` (`InvalidContentType`) fail closed as red `Invalid`.
- **Weak but verified algorithms (amber `ValidWithWarnings`)**: Allowed digests are SHA-256, SHA-384, and SHA-512; **SHA-1** is cryptographically verified and flagged amber (`WeakSha1`). Allowed signer keys are RSA / RSA-PSS `>= 2048` bits and ECDSA P-256 / P-384; **weak signer keys** (such as RSA-1024) still undergo full digest, `content-type`, and signature verification — if intact they report amber `WeakKey` (*"Signature is intact, but uses a weak signing key (below minimum key strength)"*), while tampered content still fails red (`InvalidDigest`).
- **Certificate chain (`auth_level = 2` / `WeakChain`), timestamps, and offline-only trust**: Certificate chains (both signer and TSA) are capped at depth 10 (`kMaxCertChainDepth`) and validated at OpenSSL authentication level `2` (`kVerifierCertAuthLevel`, rejecting RSA/DSA/DH `< 2048` bits, EC `< 224` bits, and MD5/SHA-1 certificate signatures uniformly across OpenSSL 3.0 and 3.5); weak chain keys or digests are surfaced as an amber warning (`WeakChain`). Signer certificates must permit signing KeyUsage (`digitalSignature` or `nonRepudiation`) and a signing ExtendedKeyUsage when present, and are validated strictly offline without CRL or OCSP network lookups (`NotCheckedOffline`). A verified RFC 3161 timestamp from a trusted TSA sets the certificate evaluation time; claimed `signingTime` attributes never excuse an expired certificate. Integrity failures always override certificate trust to produce a red invalid badge.
- **CA bundle discovery & Flatpak trust boundary**: System CA discovery (`discoverCaBundle`) checks `SSL_CERT_FILE`, OpenSSL's compiled-in default (`pdf_sig_verifier --default-ca-path`), then `/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/cert.pem`, and `/etc/pki/tls/cert.pem`, accepting only the first usable regular file `<= 4 MiB`. Inside Flatpak, this resolves the runtime CA bundle (`org.kde.Platform//6.10`), not host enterprise roots or AATL/EUTL PDF signing lists.
- **Whitespace-tail coverage tolerance**: An uncovered tail of at most 4 bytes (`kMaxBenignWhitespaceTailBytes`) containing only PDF whitespace after the last intact signature is treated as covering the whole document (preventing false alarms on trailing newlines); longer tails or any non-whitespace byte are reported as `ModifiedAfterSigning`.
- **Size, depth, timeout, and count caps**: Signed PDFs are capped at 512 MiB (`kMaxSignedPdfBytes`), decoded CMS `/Contents` payloads at 256 KiB (`kMaxCmsBlobBytes`), passed CA-bundle regular files at 4 MiB (`kMaxCaBundleBytes`), returned helper strings at 1 KiB each (`kMaxVerifierStringBytes`), worker metadata strings at 128 B (`/SubFilter`, `/M`) and 1 KiB (`/Reason`, UTF-8 truncated with 512 KiB raw read cap), ASN.1 container nesting depth at 32 (`kMaxAsn1NestingDepth`), helper wall-clock verification timeout at 5 s per signature (with `RLIMIT_AS` 256 MiB and `RLIMIT_CPU` 10 s), and verified signatures per document at 64 (`kMaxSignaturesPerDocument`; documents with more than 64 signatures report the total count, return/verify only the first 64, and flag an amber warning badge rather than green).
- **Strict `/Contents` gap format**: The ByteRange gap must be delimited by `<` and `>`, contain only ASCII hex digits and PDF whitespace, and have only zero (`0x00`) padding bytes after the outer DER element length.
- **Verification starts asynchronously after open (`View > Verify Signatures`, enabled by default)**: Background signature verification is enabled by default (toggleable and persisted via `View > Verify Signatures`). When enabled, signature verification runs off the GUI thread (one document at a time) after a signed document loads, after each incremental save, and after crash recovery, updating the Signatures sidebar tab and status-bar badge (the Signatures tab appears only for documents with signatures). Closing or switching documents cancels in-flight verification and terminates the helper process cleanly. Verification is bound to the exact descriptor opened with the document (`O_RDONLY | O_CLOEXEC | O_NOCTTY`); modifying the opened inode on disk (appending bytes or changing its modification time) reports `DocumentChangedOnDisk` (`CannotVerify`, prompting the user to reopen), whereas replacing the path via `rename()` continues verifying the retained open inode that is actually displayed.
- **Sanitized plain-text certificate & metadata display**: All PDF- and certificate-derived strings in the Signatures panel pass through strict UTF-8 decoding, C0/C1 control and newline collapsing, bidirectional control stripping, full Unicode `Default_Ignorable_Code_Point` plus blank/replacement (`U+2800`, `U+FFF9`–`U+FFFC`) stripping, stacked combining-mark capping (at most 3 combining marks per base character), mixed Latin + Cyrillic/Greek flagging, and scalar length capping. All labels render strictly as plain text with clipped heights, an unusual-character notice whenever characters are stripped or flagged, and a `"(no name)"` placeholder if a name sanitizes to empty. Claimed signing times are always labeled `(not verified)` and never shown as verified timestamps. **Homoglyph limit:** a signer name written entirely in Cyrillic (or entirely in Greek) that visually imitates a Latin brand name is **not** caught by the mixed-script flag; inspect the panel's full Subject, Issuer, and SHA-256 fingerprint lines to confirm the signer's identity.
- **Status-aware signature-impact warnings (no PDF-derived text)**: Mutating flows (`Save`, `Save As`, save-before-close, `Organize Pages`, `Split PDF`, `Export Flattened PDF`, Burn-in Redaction, and the first persistent crop, persistent rotate, or annotation edit on a signed document) consult the pure Qt-free `SignatureImpactAdvisor`. Signature counts and declared `/DocMDP` certification levels are populated from the worker metadata call even when `View > Verify Signatures` is off or verification is unavailable; verification results refine the wording with exact valid, warning, unverifiable, and already-invalid counts. Incremental save dialogs and the non-blocking first-edit info bar explain that changes are appended after the signed content (with an extra note when a certification signature forbids changes) and offer `Save a Copy…` for in-place saves; rewrite dialogs explain that signatures are not carried into the new file while the original remains unchanged (and the worker's `SignedNotAcknowledged` refusal stays authoritative). Warning dialogs and info bars **never include PDF-derived text** (no signer names, reasons, or certificate strings) and render strictly as plain text.
- **Linux-only verification**: `pdf_sig_verifier`, `pdf_sig_runner`, and the Linux descriptor-bound orchestrator run only on Linux/Unix targets; Windows development builds compile a stub that reports verification as unavailable (`CannotVerify`, explicitly stating this does not mean the signature is invalid) while still building the pure Qt-free `pdf_sig_structure` library.

