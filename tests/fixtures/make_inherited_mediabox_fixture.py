#!/usr/bin/env python3
"""Deterministic generator for tests/fixtures/inherited_mediabox_1000p.pdf.

Produces a 1,000-page PDF where every leaf /Page omits /MediaBox and /CropBox
(inheriting /MediaBox [0 0 612 792] and /CropBox [40 50 540 700] from /Pages),
and every page references a shared ~1 MB /Image XObject (/Im1).
"""
import os
import sys


def build_shared_image_bytes(width=580, height=600):
    row = bytes(
        c for x in range(width)
        for c in ((x * 13 + 31) & 0xFF, (x * 7 + 97) & 0xFF, (x * 5 + 53) & 0xFF)
    )
    # Vary per row slightly while keeping periodic structure git-pack friendly.
    rows = bytearray(width * height * 3)
    stride = width * 3
    for y in range(height):
        offset = y * stride
        delta = (y * 3) & 0xFF
        rows[offset:offset + stride] = bytes((b ^ delta) for b in row)
    return bytes(rows)


def generate_pdf(out_path, page_count=1000):
    img_w, img_h = 580, 600
    img_bytes = build_shared_image_bytes(img_w, img_h)

    # Object allocation:
    # 1: Catalog
    # 2: Pages root (with inherited /MediaBox [0 0 612 792] /CropBox [40 50 540 700])
    # 3: Shared Helvetica Font
    # 4: Shared ~1 MB Image XObject
    # 5..5+2*page_count-1: alternating Page object (5+2*i) and Content stream (6+2*i)
    total_objs = 4 + 2 * page_count
    kids = " ".join(f"{5 + 2 * i} 0 R" for i in range(page_count))

    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0] * (total_objs + 1)

    def write_obj(obj_id, body_bytes):
        offsets[obj_id] = len(out)
        out.extend(f"{obj_id} 0 obj\n".encode("ascii"))
        out.extend(body_bytes)
        out.extend(b"\nendobj\n")

    write_obj(1, b"<< /Type /Catalog /Pages 2 0 R >>")
    write_obj(
        2,
        f"<< /Type /Pages /Kids [{kids}] /Count {page_count} "
        f"/MediaBox [0 0 612 792] /CropBox [40 50 540 700] >>".encode("ascii"),
    )
    write_obj(3, b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")

    img_header = (
        f"<< /Type /XObject /Subtype /Image /Width {img_w} /Height {img_h} "
        f"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Length {len(img_bytes)} >>\nstream\n"
    ).encode("ascii")
    write_obj(4, img_header + img_bytes + b"\nendstream")

    resources = b"<< /Font << /F1 3 0 R >> /XObject << /Im1 4 0 R >> >>"
    for i in range(page_count):
        page_id = 5 + 2 * i
        content_id = 6 + 2 * i
        write_obj(
            page_id,
            f"<< /Type /Page /Parent 2 0 R /Resources ".encode("ascii")
            + resources
            + f" /Contents {content_id} 0 R >>".encode("ascii"),
        )
        stream = (
            f"q 240 0 0 240 120 220 cm /Im1 Do Q\n"
            f"BT /F1 14 Tf 100 620 Td (Page {i + 1} Inherited MediaBox) Tj ET"
        ).encode("ascii")
        write_obj(
            content_id,
            f"<< /Length {len(stream)} >>\nstream\n".encode("ascii") + stream + b"\nendstream",
        )

    xref_offset = len(out)
    out.extend(f"xref\n0 {total_objs + 1}\n".encode("ascii"))
    out.extend(b"0000000000 65535 f \n")
    for obj_id in range(1, total_objs + 1):
        out.extend(f"{offsets[obj_id]:010d} 00000 n \n".encode("ascii"))
    out.extend(
        f"trailer\n<< /Size {total_objs + 1} /Root 1 0 R >>\n"
        f"startxref\n{xref_offset}\n%%EOF\n".encode("ascii")
    )

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(out)
    print(f"Generated {out_path} ({len(out)} bytes, image={len(img_bytes)} bytes, pages={page_count})")


def main():
    default_out = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "inherited_mediabox_1000p.pdf"
    )
    out_path = sys.argv[1] if len(sys.argv) > 1 else default_out
    generate_pdf(out_path)


if __name__ == "__main__":
    main()
