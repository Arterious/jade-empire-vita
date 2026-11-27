"""Generate the Vita framebuffer splash and its pre-rendered milestone captions."""
import gzip
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

root = Path(__file__).resolve().parents[1] / 'assets'
art = Image.open(root/'loading.jpg').convert('RGBA').resize((960, 544), Image.Resampling.LANCZOS)
font = ImageFont.truetype('DejaVuSans.ttf', 20)
labels = ['Starting', 'Checking game files', 'Preparing game files', 'Loading libraries',
          'Linking libraries', 'Starting libraries', 'Initialising game', 'Starting game thread',
          'Preparing graphics', 'Launching game', 'Ready']
percent = [1, 5, 10, 25, 46, 60, 70, 78, 85, 96, 100]
with (root/'loading.gz').open('wb') as raw, gzip.GzipFile(fileobj=raw,mode='wb',mtime=0) as out:
    out.write(art.tobytes())
    for stage, pct in zip(labels, percent):
        strip = art.crop((260, 474, 700, 530))
        draw = ImageDraw.Draw(strip)
        draw.text((220, 28), f'{stage}  {pct}%', anchor='mm', font=font,
                  fill='white', stroke_width=2, stroke_fill='#251911')
        out.write(strip.tobytes())
