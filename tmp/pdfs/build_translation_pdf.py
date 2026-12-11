from pathlib import Path
import html
import re

from reportlab.lib import colors
from reportlab.lib.enums import TA_CENTER
from reportlab.lib.pagesizes import A4
from reportlab.lib.styles import ParagraphStyle, getSampleStyleSheet
from reportlab.lib.units import mm
from reportlab.pdfbase import pdfmetrics
from reportlab.pdfbase.ttfonts import TTFont
from reportlab.platypus import (
    Image,
    PageBreak,
    Paragraph,
    SimpleDocTemplate,
    Spacer,
)


ROOT = Path(r"C:\Users\JdasK\Desktop\CG_2-main")
SOURCE = ROOT / "translation" / "chapter_01" / "01_vectors.md"
OUTPUT = ROOT / "output" / "pdf" / "directx12_ru_ch01_section_1_1.pdf"
IMAGES = ROOT / "tmp" / "pdfs" / "chapter01_pages"

pdfmetrics.registerFont(TTFont("Arial", r"C:\Windows\Fonts\arial.ttf"))
pdfmetrics.registerFont(TTFont("Arial-Bold", r"C:\Windows\Fonts\arialbd.ttf"))

styles = getSampleStyleSheet()
base = ParagraphStyle(
    "BodyRU",
    parent=styles["BodyText"],
    fontName="Arial",
    fontSize=10.4,
    leading=14.2,
    textColor=colors.HexColor("#20242A"),
    spaceAfter=7,
    allowWidows=0,
    allowOrphans=0,
)
h1 = ParagraphStyle(
    "H1RU",
    parent=base,
    fontName="Arial-Bold",
    fontSize=21,
    leading=25,
    textColor=colors.HexColor("#153B66"),
    spaceAfter=14,
)
h2 = ParagraphStyle(
    "H2RU",
    parent=base,
    fontName="Arial-Bold",
    fontSize=15,
    leading=19,
    textColor=colors.HexColor("#1D5A8A"),
    spaceBefore=8,
    spaceAfter=10,
)
h3 = ParagraphStyle(
    "H3RU",
    parent=base,
    fontName="Arial-Bold",
    fontSize=12.3,
    leading=16,
    textColor=colors.HexColor("#2B6088"),
    spaceBefore=8,
    spaceAfter=7,
)
h4 = ParagraphStyle(
    "H4RU",
    parent=base,
    fontName="Arial-Bold",
    fontSize=11,
    leading=14,
    textColor=colors.HexColor("#333333"),
    spaceBefore=6,
    spaceAfter=6,
)
quote = ParagraphStyle(
    "QuoteRU",
    parent=base,
    leftIndent=9 * mm,
    rightIndent=5 * mm,
    borderColor=colors.HexColor("#78A8CF"),
    borderWidth=1,
    borderPadding=6,
    backColor=colors.HexColor("#F2F7FB"),
)
list_style = ParagraphStyle("ListRU", parent=base, leftIndent=7 * mm, firstLineIndent=-4 * mm)
appendix_title = ParagraphStyle(
    "AppendixTitle",
    parent=h1,
    alignment=TA_CENTER,
    fontSize=18,
)


def inline_markup(text: str) -> str:
    text = html.escape(text, quote=False)
    text = re.sub(r"`([^`]+)`", r'<font name="Courier">\1</font>', text)
    text = re.sub(r"\*\*([^*]+)\*\*", r"<b>\1</b>", text)
    text = re.sub(r"(?<!\*)\*([^*]+)\*(?!\*)", r"<i>\1</i>", text)
    return text


def flush_paragraph(story, parts, style=base):
    if not parts:
        return
    text = " ".join(part.strip() for part in parts).strip()
    if text:
        story.append(Paragraph(inline_markup(text), style))
    parts.clear()


def markdown_story(markdown: str):
    story = []
    paragraph = []
    for raw in markdown.splitlines():
        line = raw.rstrip()
        if not line:
            flush_paragraph(story, paragraph)
            continue
        if line.startswith("#### "):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line[5:]), h4))
        elif line.startswith("### "):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line[4:]), h3))
        elif line.startswith("## "):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line[3:]), h2))
        elif line.startswith("# "):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line[2:]), h1))
        elif line.startswith("> "):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line[2:]), quote))
        elif re.match(r"^\d+\.\s", line):
            flush_paragraph(story, paragraph)
            story.append(Paragraph(inline_markup(line), list_style))
        elif line.startswith("   ") and story:
            story.append(Paragraph(inline_markup(line.strip()), list_style))
        else:
            paragraph.append(line)
    flush_paragraph(story, paragraph)
    return story


def footer(canvas, doc):
    canvas.saveState()
    canvas.setFont("Arial", 8)
    canvas.setFillColor(colors.HexColor("#6B7280"))
    canvas.drawString(18 * mm, 12 * mm, "Перевод: глава 1, раздел 1.1")
    canvas.drawRightString(A4[0] - 18 * mm, 12 * mm, str(doc.page))
    canvas.restoreState()


OUTPUT.parent.mkdir(parents=True, exist_ok=True)
doc = SimpleDocTemplate(
    str(OUTPUT),
    pagesize=A4,
    leftMargin=20 * mm,
    rightMargin=20 * mm,
    topMargin=18 * mm,
    bottomMargin=20 * mm,
    title="Введение в программирование 3D-игр с DirectX 12 - глава 1, раздел 1.1",
    author="Перевод на русский язык",
)
story = markdown_story(SOURCE.read_text(encoding="utf-8"))
story.extend(
    [
        PageBreak(),
        Paragraph("Исходные иллюстрации и формулы", appendix_title),
        Paragraph(
            "Ниже приведены исходные страницы 3-9 первой главы. Они сохранены как визуальное приложение, чтобы схемы, обозначения и расположение формул можно было сверять без потерь.",
            base,
        ),
        Spacer(1, 5 * mm),
    ]
)

max_width = A4[0] - 24 * mm
max_height = A4[1] - 30 * mm
for image_path in sorted(IMAGES.glob("source-*.png")):
    story.append(PageBreak())
    img = Image(str(image_path))
    scale = min(max_width / img.imageWidth, max_height / img.imageHeight)
    img.drawWidth = img.imageWidth * scale
    img.drawHeight = img.imageHeight * scale
    story.append(img)

doc.build(story, onFirstPage=footer, onLaterPages=footer)
print(OUTPUT)
