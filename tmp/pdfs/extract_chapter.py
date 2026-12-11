from pathlib import Path
import json

import pdfplumber


PDF = Path(r"C:\Users\JdasK\Downloads\Introduction to 3D Game Programming with DirectX® 12.pdf")
OUT = Path(r"C:\Users\JdasK\Desktop\CG_2-main\tmp\pdfs\chapter_01_source.json")
START = 37
END = 69


pages = []
with pdfplumber.open(PDF) as book:
    for pdf_page in range(START, END + 1):
        page = book.pages[pdf_page - 1]
        pages.append(
            {
                "pdf_page": pdf_page,
                "book_page": pdf_page - 34,
                "width": page.width,
                "height": page.height,
                "text": page.extract_text(layout=True) or "",
            }
        )

OUT.write_text(json.dumps(pages, ensure_ascii=False, indent=2), encoding="utf-8")
print(f"wrote={OUT}")
print(f"pages={len(pages)}")
print(f"characters={sum(len(page['text']) for page in pages)}")
