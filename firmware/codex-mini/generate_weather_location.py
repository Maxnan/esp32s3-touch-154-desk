"""Regenerate the LVGL location bitmap after editing WeatherConfig.h.

Uses the installed Windows Microsoft YaHei font and Pillow at development
time. Neither is needed by the firmware or device.
"""
from pathlib import Path
import re
from PIL import Image, ImageDraw, ImageFont

base = Path(__file__).resolve().parent
config = (base / "WeatherConfig.h").read_text(encoding="utf-8")
match = re.search(r'WEATHER_LOCATION_NAME\[\]\s*=\s*"([^"]+)"', config)
if not match:
    raise SystemExit("WEATHER_LOCATION_NAME not found")
name = match.group(1)
font = ImageFont.truetype(r"C:\Windows\Fonts\msyh.ttc", 17)
box = font.getbbox(name)
width, height = box[2] - box[0] + 2, 22
img = Image.new("L", (width, height))
ImageDraw.Draw(img).text((1 - box[0], 1 - box[1]), name, font=font, fill=255)
pixels = list(img.getdata())
lines = [", ".join(str(v) for v in pixels[i:i+20]) for i in range(0, len(pixels), 20)]
pixel_text = ",\n  ".join(lines)
output = f'''#pragma once
// Generated from WeatherConfig.h by generate_weather_location.py.
static const uint8_t weatherLocationPixels[] = {{
  {pixel_text}
}};
static const lv_img_dsc_t weatherLocationImage = {{
  .header = {{ .cf = LV_IMG_CF_ALPHA_8BIT, .always_zero = 0, .reserved = 0,
              .w = {width}, .h = {height} }},
  .data_size = sizeof(weatherLocationPixels), .data = weatherLocationPixels
}};
'''
(base / "WeatherLocation.h").write_text(output, encoding="utf-8")
print(f"Generated {name}: {width}x{height}")
