# FCC (Fan See See) User Guide

- Software name: **FCC** (Chinese name 风吹吹, "Fan See See"; the program file is `FanSeeSee.exe`, command-line proxy `fcc.exe`)
- What it does: add a touch of wind to your cherished landscape photos and bring those vivid memories back to life.

Chinese guide: [使用说明](./user-instruction.md)

---

## 1. What kind of software is this?

FCC is a photo viewer that turns still photos into something **alive and natural**. Open a picture and, with a few simple moves, you can make the photo show:

- Sea and lake surfaces rising in waves with the wind, river water flowing, ponds shimmering, fish swimming under the water
- Clouds drifting slowly; insects and birds crossing the sky; light changing through sunrise and sunset; stars shining at night
- Rain and wind, heavy snow, hail and lightning — all kinds of weather
- Grass and leaves swaying gently
- Fallen leaves, petals and paper scraps drifting down; dandelion seeds, feathers and balloons dancing in the wind
- Curtains and clothes fluttering in the breeze

Besides "adding wind", it is also a very complete media tool:

| What it can do | Details |
|---|---|
| View photos | Almost every common image format (plus camera RAW files), and it flips through them very fast |
| Animation and video | GIF and WebP animation, plus common video such as MP4 / MKV / WebM |
| Play music | Shows the album cover and lyrics; lyrics can even be downloaded automatically |
| View 3D models | FBX, GLB, glTF — rotate the view, zoom in and out |
| Edit photos | A built-in photo editor: layers, brushes, text, shapes, colour adjustment, filters, beauty retouching |
| Screenshots and recording | Capture the current picture or the whole screen, and record the "windy" scene into a video |
| Sharing | Bundle your picture together with its effects into a tiny program a friend can just double-click |
| Desktop background | Turn a moving picture into your Windows desktop wallpaper |

FCC is developed on the principle of "make full use of the hardware you already have", and it renders with the GPU, so **a decent graphics card gives the best experience**. A modest card — or none at all — is fine too: set the dynamic mode to `static` and FCC becomes a clean, fast image viewer.

---

## 2. Installation

### Install

1. Download `fcc-setup-<version>-x64.exe` from the Releases page.
2. Double-click it. The first screen is the **User Agreement**; accept it to reach the install options.
3. If your machine is not powerful enough, FCC says "Insufficient hardware, effects recommended off" — keeping effects off is smoother (you can force them on, but performance will be poor).
4. When you install, it puts the program into your own user folder, registers "open images with FCC" on double-click, adds picture thumbnails to File Explorer, and creates shortcuts plus uninstall information.
   - If a Windows permission (UAC) window appears on the way, just click "Yes".
5. **During installation, or on the first run, the effects are prepared in advance — roughly 1 to 5 minutes** (depends on your machine). Wait for the "Done" message before you start; if this step was skipped, the first picture you open will finish it automatically.

After that, **double-click any picture to view it, edit it and add effects** — there is no separate "main window" to open.

---

## 3. The interface: all you see is the picture

FCC has an extremely clean interface: the window contains only the picture — no frame, no toolbars.

A few things worth knowing:

- **Everything outside the picture is transparent**: clicks there pass through to your desktop, so FCC never gets in your way.
- **The info bar** hides as a thin strip at the very top of the screen: push the mouse to the top edge and it appears; leave it alone and it hides again. It holds:
  - File name and camera shooting information (time, lens settings, and so on)
  - The "FCC <version>" text: click it → open **Settings → About**
  - Previous / Play-Pause / Next (in picture mode "Play" is the slideshow switch)
  - **FX Level** switch, screen refresh (FPS) mode, wheel mode (`Wheel: Zoom` / `Wheel: Switch`)
  - Hide the picture, keep on top (Topmost), Quick Exit mode, allow multiple instances
  - Minimise (hide the picture), Exit
- **The right-click menu** is the entry point for everything: right-click on the picture to see all functions. On first use, open it and browse.

> Tip: the small blue messages that appear on screen often carry a "Don't show again" link; clicking it stops that message from appearing again. You can restore them in **Settings → General → Toast tips**.

### Opening pictures and browsing them

- **Double-click an image file** (the association is created at install time), or right-click the file and choose "Open with FCC".
- Press **O** inside the program, or use the right-click menu **Open...**, to pick a picture. Once you pick one, **every other picture in that folder can be browsed with ← / →**.
- The right-click menu **File Operations → Sort By** sorts by name, time, type or size, and lets you flip ascending/descending.
- **Slideshow**: click the "Play" button on the info bar and pictures advance automatically at the set interval (the interval in seconds lives in **Settings → General**).
- Want to hide the picture but keep the program around? Press **H** (or menu **Image Display → Hidden**). Bring it back by clicking the taskbar icon or the info bar.

### Window behaviour: Topmost, Hidden, Quick Exit, multiple instances

- **Topmost**: keeps the picture above every other window — handy when you compare things side by side.
- **Hide the picture (H)**: the picture is put away while the program stays alive; restore it from the taskbar icon or the top info bar.
- **Quick Exit mode**: on, it means "in and out" — when you open another picture later, this window is replaced by the new one instead of piling up background programs. Turn Quick Exit off (the program then "stays resident") and this window remains in the background and is not replaced by a new one.
- **Allow multiple instances**: with it on you can open several windows for different pictures at once (they automatically become resident and never kill each other); with it off, only the newest one stays. Playing music always keeps the program resident — your music is never swapped away mid-song.
- Windows acting as a desktop background, busy taking screenshots/recordings, or busy inside an extension are protected and never closed by the rules above.

---

## 4. The mouse and keyboard actions you will use most

| Action | Result |
|---|---|
| Hold the left mouse button and drag | Move the picture |
| Wheel up / down | Zoom in / out (can be changed to "flip pictures" in Settings or on the info bar) |
| Ctrl + wheel | Previous / next picture |
| Shift + wheel | Volume up / down |
| Alt + wheel | Video forward / backward |
| Double-click left button | Full screen (click again for original size, again for the previous window size) |
| ← / → | Previous / next picture |
| ↑ / ↓ | Zoom in / out |
| Alt + arrow keys | Nudge the picture position bit by bit |
| Home / End | Jump to the first / last picture |
| PageUp / PageDown | Jump about one tenth of the list forwards / backwards |
| R | Rotate 90° clockwise (Ctrl+←/→ rotate counter-clockwise/clockwise) |
| Shift + R | Rotate 1° clockwise (fine tuning) |
| Y | Show at original size (100%) |
| F | Toggle full screen (same as double-click) |
| Space | Pause / resume (video, GIF and other animation, music; it does nothing on a still picture — use the info bar "Play" button for slideshows) |
| P | Open / close the **Effects** panel |
| B | Enter / leave **Area Edit** (draw the zones that should move) |
| T | Open / close **Image Parameters** (settings for this picture only) |
| J | Open / close **Airwave / Sound Field Settings** |
| K | Open / close **Weather/Sky/Ocean settings** |
| Ctrl + E | Enter the photo editor (Esc to leave) |
| F10 | Open Settings; F1 opens Key/Mouse settings; Esc first closes panels, and only exits when nothing is open |
| Alt + C | Show every constellation with its lines and star names |
| Esc or Q | Exit the program |

> **Note**: the same key means different things in different situations ("viewing / drawing / editing / watching a video") — for example H hides the picture while viewing, but is the pan tool inside the editor. Press **F1** to open **Key/Mouse** settings: it lists every action and lets you rebind keys however you like.

---

## 5. Adding wind to your photo — the core idea

Everything here lives in the right-click menu under **Physics**, or on the matching hotkeys.

| Feature | What it does | How to turn it on |
|---|---|---|
| **Motion** (whole-picture movement) | The whole photo behaves like a light veil, gently rippling and drifting with the wind — the easiest effect, and it makes the picture look three-dimensional | Menu **Physics → Motion** |
| **Local Physics** | Only one region moves, like a flag, a skirt or a curtain | First draw a zone and set its property to `Cloth` (next section), then turn on **Local Physics** |
| **Wind** | Defines the wind for the scene: strength, direction, how gusts come and how long they last — every sway follows it | Menu **Physics → Wind**; the numbers live in **Settings → Physics** |
| **Airwave / Sound Field** | Turns whatever your computer is playing into wind: a bass hit pushes the picture, and water ripples follow the music too | Press **J** |

**FX Level** (there is a switch right on the info bar, or use **Settings → General**):

- `FX:None` — no effects at all, just an ordinary viewer; the cheapest option.
- `FX:Low / FX:Mid / FX:High` — fixed levels.
- `FX:Auto` (default) — raises quality when the picture runs smoothly, lowers it when it stutters.
- On weaker hardware this shows "Effects not installed"; you can reinstall and tick the option to force effects on, but it may stutter noticeably.

---

## 6. Marking the parts that should move (Area Edit and wireframes)

To get "only the lake surface ripples, only the trees sway, the house stays rigid", use **Area Edit** to draw the zones — inside the program these outlines are called *wireframes*.

### Basic workflow

1. Press the **B** key on the keyboard (or menu **Physics → Area Edit**) to enter drawing mode.
2. **Hold the right mouse button and drag** to draw an outline; you can enclose the rough area first.
3. Then drag the **dots on the outline** with the left mouse button until it hugs the real edge; press **A** to add a dot, **D** to delete one.
4. Don't want to trace it by hand? Hover over a dot:
   - **Shift + A** — *Auto-fit contour*: the program pulls the outline onto the object's edge for you (adjust "tolerance", "expand/shrink", "granularity" until it fits).
   - *Semantic* — finds sky, water, forest, grass or faces automatically according to the outline's property and generates the zone.
5. Other frequent edits: wheel to zoom, right button to rotate, hold the shown modifier combination to move the whole outline, **Tab / Shift+Tab** to change which one is on top; **J** cuts an outline into two (**Sever curve**); **H** merges connected outlines (**Merge Wireframes**); **X** removes overlapping duplicates (**Trim Overlaps**); **Shift+S** separates one outline into its own layer (**Separate Wireframe**).
6. **Ctrl+Z undo / Ctrl+Y redo** — mistakes are never fatal.

### The wireframe's property decides how that region behaves

Hover over a dot on the wireframe and press **E** → choose inside **Wireframe Settings**:

| Property | How this region behaves |
|---|---|
| `Water` | A live water surface appears; you can swipe water ripples with the mouse, it interacts with the sound field, and combined with "Ocean" it becomes a more convincing 3D wave effect |
| `Sky` | This area is replaced by a moving sky (only with a Sky wireframe do the skyline, clouds, sun, moon and stars land in the right place) |
| `Ground` | Rain splashes and water ripples from landing drops appear only here (with no Water wireframe, ripples cover the whole picture) |
| `Cloth` | Joins **Local Physics**: flutters and deforms like a flag |
| `Ornament` | Swings like a wind chime or a lantern (swinging only, no cloth deformation) |
| `Forest` | Trees sway in the wind |
| `Grass` | Grass sways in the wind |
| `Prop` | The whole region drifts with **Motion** as one rigid piece, without deforming inside; rain/snow/cloud/fog avoid it |
| `Face` | Moves rigidly like `Prop`, without deforming; weather effects avoid it (great for portraits) |

With no wireframes at all, the program still has default behaviour: every region is treated as `Prop`, so turning on **Motion** makes the whole picture drift slightly together.

---

## 7. Adding effects (falling leaves, rain, snow, fireworks, fireflies…)

Press **P** (or the menu **Effects**) to open the effects panel and pick a category — the program then scatters particles over the picture. As always, a wireframe can limit them to "only inside this zone".

Built-in effect categories:

| Category | Description |
|---|---|
| Falling leaves / petals / dandelion / paper scraps | Light things that float along with the wind |
| Light stream (glow, electric field) | Ribbons of light, arc-like glow |
| Birds / fish shoals | Flocks flying past, schools swimming by |
| Rain | Rain streaks that splash when they land and make ripples (needs a `Water` zone) |
| Snow / hail | Falling snow, hailstones |
| Fire / smoke | Flames; white cloud, dark cloud, steam, mist, poison gas, heat haze, acid mist, cooking smoke, black smoke, incense |
| Fireworks | Fireworks with sound effects |
| Water ripples | Ripples spread over the whole picture |
| Insect | Butterflies, bees, dragonflies and so on — **they react to your mouse** |
| Bubbles | Floating like soap bubbles |

You can also **import a 3D model (FBX / GLB / glTF) as an effect**: the model becomes a flying "particle". Models with animation let you choose which action to play, and several models can be merged into one.

When you are happy with it, remember to save the effect (see "keeping and carrying the effects away" in the next section).

---

## 8. Sky, weather and ocean

Press **K** (or menu **Physics → Weather/Sky/Ocean settings**) to open this panel. It is divided into **Sky presets**, **Sky & atmosphere / Clouds**, **Weather particles (rain/snow/hail/lightning)** and **Ocean presets / Ocean water**.

### Sky

- First draw a wireframe with the property `Sky` above the horizon — only then does the sky appear in the right place (the panel tells you what is missing).
- Adjustable: time of day (sunrise, noon, sunset; it can also cycle day and night automatically), sun direction and height, moon phase, star brightness and orientation, picture exposure, air turbidity (clear blue sky to hazy), horizon fog.
- Clouds: coverage, density, cloud-base altitude, thickness, detail, how fast they drift and in which direction.
- **Cloud Brush**: make clouds follow your mouse — one direction pushes clouds away where you sweep, the other direction paints cloud bands where you sweep.

### Weather particles

- Precipitation: rain, snow, hail (strength adjustable), plus lightning. Rain landing in a `Ground` zone splashes and creates ripples.
- **Live weather** (worth trying): turn it on and the program fetches the real weather for your location (automatic by network location, or type a city name). Rain, snow, clouds, fog and lightning — even the time of day — then match the real world. It refreshes every 30 minutes by default (interval adjustable). Switching Live weather off restores whatever you had set by hand.

### Ocean

- Draw a wireframe with the property `Water`, then choose **Ocean (3D water)** and that region becomes real water: refraction, foam on wave crests, sun glitter and cloud shadows are all adjustable.
- Without Ocean selected, the water zone still gets basic ripples (driven by the "Water ripples" effect or by Airwave).

### Stars and constellations

- **Alt + C**: show every constellation line, constellation name and planet name; constellation stars get brighter.
- Hold the right mouse button and drag across the picture: at night this rotates the whole starfield (point it at the constellation you want); during the day it moves the sun.

---

## 9. Settings for this one photo (Image Parameters)

Press **T** (or menu **Image Parameters**) to open the panel for *this* picture. Anything you change here **affects only this picture**, not the others:

- **Shadow**: add a drop shadow (on/off, blur amount, opacity, spread).
- **Background Music**: give this photo a song that plays while you look at it (browse for a file + Volume).
- **Light & Color / Filters / Beauty**: brightness, contrast and colour adjustments, various style filters, and skin-smoothing/whitening beauty options — they take effect immediately.
- **Local Physics / Motion / Wind**: this picture's own "feel of the wind" (let it move only slightly, leave the rest alone).
- **Reset to global default** / **Clear per-image params**: the two "take it back" buttons.

### Keeping and carrying the effects away

| What you do | What happens |
|---|---|
| **Ctrl + Shift+S** (menu **Save to file metadata**) | Writes the effect, wind and cloud settings into the picture file itself (JPG / PNG for now). Anyone who opens the picture with FCC sees exactly the same effect |
| **Ctrl + S** (Save As / format conversion) | Saves as PNG, JPEG, WebP, AVIF, BMP, TGA, GIF, WebM, FCC and so on — the file extension decides the format |
| Save as **.fcc** | The program's own "project file": keeps layers, wireframes, effects and animation frames so you can carry on editing later. It can also be **password-encrypted** — next time you open it, click and type the password to unlock (forget the password and the contents are invisible, so choose carefully) |
| **Alt + S** (**Create Share Program**) | Packs everything into a small program a friend can double-click and run straight away (see section 14) |

---

## 10. Video, music and 3D models

### Supported formats

| Type | Common formats |
|---|---|
| Images | JPG, PNG, GIF, WebP, AVIF, BMP, TGA, TIFF, ICO, SVG, PCX, cursor files (CUR / ANI), OpenRaster (ORA), project files (FCC), Photoshop (PSD / PSB) |
| Camera RAW | CR2 / CR3 / NEF / ARW / DNG / RAF / ORF / RW2 and twenty-plus others |
| 3D models | FBX, GLB, glTF |
| Video | MP4, MKV, AVI, MOV, WMV, FLV, WebM, M4V, MPEG, TS, 3GP, VOB, OGV and others |
| Music | MP3, FLAC, WAV, OGG, M4A, AAC, Opus, WMA, APE, MIDI and others |

Video playback needs the "MPV media plugin" and WebM/recording needs its matching component. If something is missing the program downloads it in the background on its own and continues when it is done — you never have to install anything yourself.

### Video Controls

In the right-click menu **Video Controls** (the matching keys work too):

- **Space**: pause / resume
- **Shift + ← / →**: back / forward 5 seconds
- **Shift + ↑ / ↓**: speed up / slow down by 10%
- **Alt + wheel**: forward / backward
- **Hardware Passthrough**: with it on, the video is played directly by the graphics card — smoother and lighter. But some operations (arbitrary-angle rotation, left-right flip) are unavailable in passthrough mode, so turn it off if you want to do those.

### VR / panoramic video

If your video is a VR split-screen or a panorama (the program recognises this automatically), an extra **VR** menu appears:

- Choose how to watch: side-by-side or top-bottom, with three content types (plain stereo, VR180, 360° panorama).
- **FOV**: make it smaller if the picture feels distorted, bigger if it feels too narrow.
- **View mode**: *Panoramic view (no distortion when rotating)* keeps the scene stable as you turn; *Flat view (straight lines stay straight)* keeps lines straight.
- Hold the right mouse button and drag to look around; **Reset view** in the menu snaps you back to the front.

### Music

- The playback controls and the track picker live in the video panel.
- **Lyrics**: show lyrics, download them automatically, and even save lyrics into the music file itself.
- **Ctrl + Shift + → / ←**: switch the album cover picture.
- **Shift + wheel**: volume; your keyboard's volume keys and the play/previous/next media keys work directly too.

### 3D models

Open an FBX / GLB / glTF file: hold the right mouse button and drag to rotate, **W / S** to zoom in and out, **A / D** to pan. 3D viewing needs a graphics card; on pure software rendering it is not available.

---

## 11. Editing photos (the photo editor)

Press **Ctrl + E** (or menu **Edit Image**) to enter the editor; **Esc** leaves it, and it asks whether you want to save.

### Tools and keys you will use all the time

| Key | Tool |
|---|---|
| B | Brush (round, calligraphy, airbrush, flat head; with a pressure-sensitive pen the stroke width follows your pressure) |
| E | Eraser |
| F | Fill with a colour |
| G | Gradient fill (hold Shift and click two points on the canvas to set the range) |
| I | Eyedropper (pick up a colour from the picture) |
| W | Magic wand (click to select the area of similar colour) |
| M | Layer editing (move and transform layer content) |
| H | Pan the canvas |
| V | Preview mode (see the final composited result) |
| Ctrl + A / Ctrl + Shift + I / Ctrl + D | Select all / invert selection / deselect |
| Del | Delete the pixels of the selected area |
| R / Shift + H / Shift + V / Shift + R | Rotate canvas 90° / flip horizontally / flip vertically / put it back |
| F2 | Rename a layer |
| Tab / Shift + Tab | Move a shape layer up / down in the covering order |

### Layers, shapes and text

- **Layers**: add layers, drag them to reorder, lock them (so they cannot be changed by accident), rename them. A layer can also carry a "position offset" so several pictures can be stitched into one bigger picture.
- **Shape (wireframe) layers**: shapes you draw stay crisp at any zoom, and they can serve as "only inside here" boundary lines; Ctrl + wheel adjusts pressure/thickness; merging, de-duplicating, separating and cutting are supported.
- **Text**: just type straight onto the canvas; font, size, colour, outline and more are adjustable.
- **Open as layer**: press **Shift + O** to bring another picture in as a new layer of the current one.

### Colour adjustments and beauty

**Light & Color**, **Filters** and **Beauty** all preview live. When you are happy, click **Apply** to actually paint the effect into the layer (otherwise it stays a temporary preview). The same adjustments can also be done in **Image Parameters**, where they change how the picture is *displayed* without touching the original file.

### Animation and canvas size

- The frames of GIF / WebP / WebM animation can be edited as a layer group, and you can change how long each frame stays.
- There is a dedicated SVG panel (SVG is the common web graphics format) for editing simple animated graphics.
- **Canvas settings** changes the canvas size: either stretch the picture to the new size, or keep the picture untouched and only enlarge the drawable area (for example when stitching a bigger image).

---

## 12. Screenshots and screen recording

| What you want | How |
|---|---|
| Open the capture settings panel | **F9** (or menu **Screenshot & Recording**) |
| Capture the current picture (a video or animation gives you that frame) | **F11** |
| Start / stop recording | **F8** |
| Full-screen region capture (drag a box around a part yourself) | **Ctrl + Alt + X**; you can also set a global hotkey in **Settings → Key/Mouse** so you can capture at any moment |

The panel lets you choose: the save folder, image format (PNG lossless / JPEG) and quality; video resolution or scale factor, quality, codec (H.264 / HEVC), frame rate, maximum length, whether the interface is included, and whether sound is recorded and at what quality.

Note: recording video normally needs the video encoding chip on your graphics card — the program tells you "No hardware encoder detected" if there is none; a save path that is too long can also fail.

---

## 13. Setting a moving picture as your desktop background

Right-click menu **Windows Desktop Background** → **Clone / Fit (recommended) / Stretch / Cancel**.

- Afterwards your desktop shows this "moving" picture.
- **Cancel** restores your system's original wallpaper.
- Right after downloading, before installing, this entry is greyed out (install first).

---

## 14. Sending your work to a friend (Create Share Program)

Press **Alt + S** (or menu **Create Share Program**):

- The program builds a runnable file that contains **your current picture (or music) + all the effect settings + optionally the background music and cover**.
- Your friend just double-clicks it and sees the effect you made — no installation, no setup needed — and **it cannot delete or change your original file** (read-only display).
- If your friend chooses to install it and use it for a month, you earn one wish star.

---

## 15. What is inside Settings (F10)

The settings window has five tabs; the close button is at the bottom right.

### General

- **Language**: Simplified Chinese, English, Japanese, German, French, Spanish.
- **File association**: tick which formats FCC opens (grouped into images / video / music); there is also a master switch for thumbnails in File Explorer.
- **FX Level** (`FX:None / FX:Low / FX:Mid / FX:High / FX:Auto`).
- **Display**: default display width, how many pictures to preload, refresh-rate mode (V-Sync / custom cap / Unlimited), edge smoothing (off / Standard / High / Ultra), info-bar dwell time, slideshow interval, toast message duration and width, background-loading notices, keep window on top, default Quick Exit mode, allow multiple instances, disable crash reports.
- **UI font and size**, **Theme color**: Black and White themes, plus the special themes Mystic, Fresh and Dusk; Background Color, Text Color and Accent Color can all be customised.
- **Toast tips**: lists every small message that has appeared; unticking one stops it from popping up again (the same as clicking "Don't show again"); a "Disable" checkbox turns off all toast messages at once.
- **Shadow**: on/off, blur radius, opacity, spread.
- **Music & video**: auto-hide the video/music panel, panel height, lyric font size, font and colour.
- **Interaction and zoom**: click and drag sensitivity, long-press timing, how fast pictures flip when a key is held, zoom speed and animation duration.

### Physics

Three groups of detailed numbers for Local Physics, Motion and Wind (gravity, mesh density, damping, stiffness, spring, initial impulse, wind strength and direction, gust intervals and so on), each with a **Reset** button. If you don't know what to change, leave them alone — the defaults have been tuned.

### Key/Mouse

Lists every bindable action (grouped into navigation, view, editing, display, window, media and so on); click an entry and press a new key to rebind it. The **global screenshot hotkey** is set here too. F1 itself is fixed and cannot be rebound.

### Extensions

See the next section.

### About

Version and build time, software introduction, the full User Agreement, third-party open-source licences, **Check for Updates**, **Pay or Donate**, **Wish tree**, **Open Install Folder**, crash-report settings. You can also repack the current install folder into a setup file, handy for carrying it to another machine.

---

## 16. Extensions (plugins and scripts)

- Four components ship with the program: the **MPV media plugin** (video and music), the **WebM/AV1 video plugin**, the **Lua script engine**, and the **video encoding / screen recording plugin**. They are filled in automatically when needed — if one is missing you get a notice and it downloads in the background.
- In **Settings → Extensions** you can see the installed extensions, enable or disable them, download extensions written by other people from the **extension market**, or add an extension file that already sits on your computer.
- Before downloading from the market you get a risk notice: third-party extensions are not fully controlled by this software, so judge for yourself and accept the consequences of using them.
- Some extensions are paid: downloading one automatically starts a **trial**; payment and activation are provided by the extension's own author — after paying, activate as they instruct and your machine records the status.
- Extensions can add entries to the right-click menu (for example "Set as cover").

---

## 17. Cost, wish tree and privacy

### Cost

- The software is still under development: **free for a limited time**.
- **The source code is open, but the software is not free**: you may read it, learn from it and compile it yourself, but you may not redistribute modified code or your compiled program to others.
- The principle is **"use first, pay later"**: if you have used it for a full year and are happy with it, please pay to support it; if you are not happy, stop using it and delete it — no payment needed.
- Payment channels: **Alipay** (CNY) or **PayPal** (USD), opened from the About page. If you insist on paying early, anything beyond your billed time counts as an unconditional donation; donors may receive unbilled usage time.
- Billing is paused while you hold at least **5 wish stars**, and also during the donation thank-you period.

### Wish tree

- The **Wish tree** on the About page is where everyone posts feature wishes.
- Spending **1 wish star** publishes a new wish, or a branch wish underneath an existing one; you can also add a star to wishes you support or take one away from dubious ones (opposing a malicious wish may get your star back plus a reward, decided by moderation).
- Every wish has a status (discussing, evaluating, rejected, in development) and progress notes.
- How wish stars are earned: **creating a share program and sharing it successfully**, and **paying or donating**.

### Privacy (short version)

- By default only **checking for updates** touches the network (automatically installing updates is off by default).
- **Crash reports are not uploaded by default**: nothing is sent unless you click Submit yourself, and file names are masked by default (your photo names stay private). Submitting needs a personal access key for GitHub, entered once, used only for crash reports and stored encrypted on your machine.
- The **AI assistant** (**Ctrl + I**) is entirely optional: until you supply a service address and key it never makes a network request. If you provide your own AI endpoint (an OpenAI-compatible interface; it can even be a local service), you can ask it in plain language to tune the effects for you.
- The extension market and the payment page only connect when you open them yourself; an extension's own checkout page belongs to a third party.
- Full terms are in the software's **User Agreement** and the privacy policy.

---

## 18. Frequently asked questions

**The picture does not move at all, it behaves like a plain viewer?**
Check whether FX Level on the info bar / in Settings is `FX:None` or shows "Effects not installed"; then check whether **Motion** and **Local Physics** are on under **Physics**. To move only part of the picture you need a wireframe with the right property (`Cloth`, `Forest`, `Grass`, and so on).

**It feels stuttery?**
Set FX Level to `FX:Low` or `FX:None`; in **Settings → General** switch the refresh rate to V-Sync or give it a cap; turn off screen recording.

**Double-clicking an image does not open FCC?**
Re-tick the format in **Settings → General → File association**; Windows sometimes pops its "Default apps" page — pick FCC once there and you are done.

**Can't find the menu?**
Right-click on the picture. The info bar at the top only appears when you push the mouse to the very top edge of the screen.

**I clicked "Don't show again" on a tip by accident?**
Re-tick it in **Settings → General → Toast tips**.

**Recording failed, or the video has no picture?**
Read the message: with no hardware encoder try the other codec (H.264/HEVC) or a lower resolution; a save folder with too long a path also fails; turning off "Record UI" gives a clean picture.

**I opened a .fcc file and it says "encrypted"?**
Click on the picture and type the password to unlock; the arrow keys still switch between the other pictures in the folder. Forget the password and the contents stay invisible.

**The program quit unexpectedly?**
On the next start a crash-report window appears (it stays on your machine unless you upload it). You can add a note and submit it with your GitHub account, dismiss it, or tick "Don't show again".

**Effects look odd, or you want to prepare the effects again?**
When you reinstall, the installer's finish page has a **Clear GPU shader cache** checkbox (ticked by default). "Shader" just means the small programs behind the effects; after clearing them, the first run prepares everything again and takes a little time.

**Does it work on Linux / macOS?**
The main platform is Windows; on Linux it can run through a compatibility layer (see the project document `docs/wine-linux.md`).

---

## Appendix: key reference table

> The same key means different things in different situations — **F1** (Key/Mouse settings) always shows the truth.

### Browsing and display

| Key | Function |
|---|---|
| ← / → | Previous / next picture |
| Home / End | First / last picture |
| PageUp / PageDown | Jump about 1/10 of the list back / forward |
| ↑ / ↓, wheel | Zoom out / in (the wheel can be switched to flipping pictures) |
| Ctrl + wheel | Switch picture |
| Alt + arrow keys | Nudge the picture position |
| R, Ctrl + ← / → | Rotate 90° |
| Shift + R | Rotate 1° |
| Y | Original size (100%) |
| F, double-click left button | Full screen (three states cycling) |
| H | Hide / restore the picture |
| B | Area Edit (draw wireframes) |
| T | Image Parameters (this picture only) |
| P | Effects panel |
| Ctrl + P | Performance panel (frame rate and so on) |
| J / K | Airwave settings / Weather-Sky-Ocean settings |
| Alt + C | Show all constellations |
| F10 / F1 | Settings / Key-Mouse settings |
| Ctrl + Shift + O | Open the install folder |
| Esc / Q | Exit (Esc first closes whatever panel is open) |

### Files and saving

| Key | Function |
|---|---|
| O / Shift + O | Open a file / open as a layer (editor) |
| Ctrl + C / Ctrl + X | Copy / cut the current file to the clipboard (while drawing or editing: copy / cut the shape) |
| Ctrl + V | Paste the shape you just copied or cut (drawing and editing) |
| Del | Move to Recycle Bin (in the editor: delete the selected pixels) |
| F2 | Rename the file (in the editor: rename the layer) |
| Shift + C | Copy the file path |
| Ctrl + F | Open the file's location |
| Ctrl + S | Save As / format conversion |
| Ctrl + Shift + S | Save the effects into the picture itself (JPG / PNG) |
| Alt + S | Create Share Program |
| F11 / Ctrl + Alt + X | Capture the current picture / full-screen region capture |
| F8 / F9 | Start-stop recording / capture settings |

### Keys while drawing (Area Edit)

| Key | Function |
|---|---|
| Hold right button and drag | Draw a wireframe |
| Drag a dot with the left button | Move that dot |
| E | Hovering over a dot: open/close this wireframe's settings (property, wind behaviour, and so on) |
| A / D | Add a control point / delete a control point |
| J | Cut the line into two (while hovering over a dot) |
| Shift + A | Auto-fit contour (hug the object's edge) |
| H / X | Merge overlapping lines / remove duplicate lines |
| Shift + S | Separate this line into its own layer |
| Tab / Shift + Tab | One layer up / one layer down |
| Alt + left-drag | Drag the whole line (rebindable in Key/Mouse settings) |
| Ctrl + Z / Ctrl + Y | Undo / redo |

### Video and music

| Key | Function |
|---|---|
| Space | Pause / play (video, animation, music) |
| Shift + ← / → | Back / forward 5 seconds |
| Shift + ↑ / ↓ | Slow down / speed up by 10% |
| Alt + wheel | Video position backward / forward |
| Shift + wheel, volume keys | Volume up/down, mute |
| Media play / previous / next keys | Pause, back, forward |
| Ctrl + Shift + → / ← | Switch the album cover |

### 3D model viewing

| Key | Function |
|---|---|
| W / S | Zoom in / out |
| A / D | Pan the view left / right |
| Hold right button and drag | Rotate the model |

---
