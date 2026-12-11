from pathlib import Path
import re

import pdfplumber


PDF = Path(r"C:\Users\JdasK\Downloads\Introduction to 3D Game Programming with DirectX® 12.pdf")


with pdfplumber.open(PDF) as book:
    print(f"pages={len(book.pages)}")
    for index, page in enumerate(book.pages):
        text = page.extract_text() or ""
        first_lines = " | ".join(line.strip() for line in text.splitlines()[:5])
        if 36 <= index <= 68:
            headings = re.findall(r"(?m)^\s*(1\.[1-8](?:\.\d+)?[^\n]*)", text)
            if headings:
                print(f"pdf_page={index + 1}: {headings}")
        if index >= 69:
            break
