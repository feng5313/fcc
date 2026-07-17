"""
Auto-Upscale Small Images Plugin
=================================
When an image smaller than 256x256 is displayed, automatically upscale it
using high-quality LANCZOS resampling (via Pillow if available, otherwise
falls back to built-in bilinear).

Uses on_image_loaded event (fires only when image changes, not every frame).
Skips music mode entirely — never touches display in music mode.
"""

import icc

MIN_SIZE = 256  # Minimum display dimension

# Try to import PIL for high-quality resampling
try:
    from PIL import Image
    HAS_PIL = True
except ImportError:
    HAS_PIL = False
    icc.log("upscale_small: PIL not available, using built-in bilinear")


def upscale_with_pil(rgba_bytes, w, h, new_w, new_h):
    """Upscale using PIL LANCZOS resampling (best quality)."""
    img = Image.frombytes('RGBA', (w, h), rgba_bytes)
    img = img.resize((new_w, new_h), Image.LANCZOS)
    return img.tobytes()


def upscale_builtin(rgba_bytes, w, h, new_w, new_h):
    """Fallback: use icc's built-in bilinear upscale."""
    return icc.upscale_bilinear(rgba_bytes, w, h, new_w, new_h)


def on_image_loaded(source, w, h):
    # CRITICAL: Check music mode FIRST — do NOT touch display at all
    # in music mode, otherwise album covers flash/disappear.
    if icc.viewer_get_is_music():
        return

    # Only upscale if image is smaller than threshold
    if w >= MIN_SIZE and h >= MIN_SIZE:
        icc.clear_display_override()
        return

    if not source or w <= 0 or h <= 0:
        return

    # Get original decoded pixels (full quality, not FBO-scaled)
    result = icc.get_original_pixels()
    if not result:
        icc.log("upscale_small: no pixel data available")
        return

    pixels, pw, ph = result

    # Calculate target size: scale up so the smallest dimension >= MIN_SIZE
    scale = max(MIN_SIZE / w, MIN_SIZE / h)
    new_w = int(w * scale + 0.5) & ~1
    new_h = int(h * scale + 0.5) & ~1

    # Upscale
    if HAS_PIL:
        try:
            upscaled = upscale_with_pil(pixels, pw, ph, new_w, new_h)
        except Exception as e:
            icc.log(f"upscale_small: PIL error: {e}, using builtin")
            upscaled = upscale_builtin(pixels, pw, ph, new_w, new_h)
    else:
        upscaled = upscale_builtin(pixels, pw, ph, new_w, new_h)

    # Apply as display override
    ok = icc.set_display_override(upscaled, new_w, new_h)
    if ok:
        icc.log(f"upscale_small: {source} {w}x{h} -> {new_w}x{new_h}")
    else:
        icc.log("upscale_small: set_display_override failed")


# Register event callback — fires ONLY when image changes
icc.on_image_loaded(on_image_loaded)
icc.log("upscale_small: plugin loaded (threshold=%d, PIL=%s)" % (MIN_SIZE, HAS_PIL))
