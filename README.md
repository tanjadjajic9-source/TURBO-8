# Image Trainer for Xbox (the converter)

This version of the app does not train a network. It turns each of your pictures into a **painting made of brush strokes**, on the Xbox's graphics chip, and keeps every painting as a very small **card of dials**. You can then put each original next to its painting, see how close the strokes got, and watch the painting being made stroke by stroke.

The Xbox shows a controller-friendly screen on the TV. Your phone (or any browser on the same Wi-Fi) shows a full control page.

This is **Stage C, part 1** of a three-stage plan. Stage A made the converter and the cards. Stage B added the **Gallery**: a replay that paints a picture again stroke by stroke (on the phone with a slider, on the TV with a button), a sharper live view while converting, a 1080p picture and downloads, and a small fix for faint scratch lines in enlarged paintings (see "The thinnest stroke"). Stage C adds the **Painter**, a small brain that learns how paintings are made and can then dream up new pictures or make new versions of one of your paintings (see "The Painter"). Part 1 is deliberately small: the Painter learns from simple shapes only. Learning from a big, varied collection of pictures (and the finished dream and image-to-image modes) comes in the next parts, after this one has been tried on a real Xbox.

## First start, in three steps

1. Open the app on the Xbox. The **Phone** screen shows a web address and a square code.
2. On your phone, on the same Wi-Fi, scan the code with the camera or type the address into the browser.
3. On the phone page: **Pictures** > **Add pictures**, then **Convert** > pick a detail level > **Convert**.

Nothing ever starts converting by itself. Convert starts only when you press it.

## What the converter does

For every picture the graphics chip starts from the picture's average colour and then paints brush strokes one after the other, in three flights:

| Flight | Share of the strokes | What it paints |
| --- | --- | --- |
| **Wash** | 20 % | big soft strokes that lay down the broad colours |
| **Form** | 30 % | medium strokes that build the main shapes |
| **Detail** | 50 % | small crisp strokes that follow the edges |

For each stroke the chip tries **64 candidate strokes** where the painting is still wrong, gives every candidate its best colour, keeps the best one, nudges it **3 more times** to make it a little better, and paints it. A stroke is only kept if it lowers the error by a small, fixed amount; otherwise it is written as an empty stroke (it costs nothing but its place on the card).

The result is a **card**: 3 numbers for the background colour, then 12 numbers for every stroke (where, how big, how stretched, which way, how soft, how see-through, and its colour). Every number is a whole number from 0 to 127. A card of 1,500 strokes is 18,003 bytes. A card does not depend on a picture size: it can be painted again at any size from the dials alone.

The same picture, detail level and seed give the same card (the self-test checks this on your console every time the app starts).

### Detail levels

| Level | Strokes per picture | The chip looks at the picture at |
| --- | --- | --- |
| **Low** | 500 | 64 by 64 pixels |
| **Medium** | 1,500 | 96 by 96 pixels |
| **High** | 3,000 | 128 by 128 pixels |
| **Ultra** | 6,000 | 128 by 128 pixels |

More strokes give a closer painting and take proportionally longer. Pictures are stored at 128 by 128 pixels.

### The thinnest stroke

A stroke thinner than one pixel of the picture the chip works on cannot be seen at that size, but it shows up as a thin scratch line as soon as a painting is drawn larger (on the TV, or in the 1080p picture). So the converter never uses a stroke whose short side is thinner than **0.60 pixel**. You can change this under Settings > Painting > **Thinnest stroke**: 0.60, 0.75 or 1.00 pixel, or **No limit** (how Stage A worked).

In tests on six photos (Ultra, 6,000 strokes, 128 pixels), 0.60 left the painting almost exactly as close as before (the leftover error, on a scale of 0 to 255, was 0.00 to 0.14 higher). 0.75 gives smoother strokes for 0.06 to 0.26 more leftover error, and 1.00 for 0.22 to 0.70 more. Without any limit, about 4 strokes in 10 at that setting had a short side thinner than 0.60 pixel (and about 6 in 10 thinner than one pixel).

The limit is part of what makes a card, so changing it makes new cards and the old ones stay. Cards made by Stage A (before this setting existed) stay in the Gallery and are marked "made by an older converter". They are fine at their own size; if you want them without the faint scratches when enlarged, delete them and convert the pictures again.

### The numbers you will see

- **Speed** is strokes per second, counted over everything the chip painted. This is the number to compare between detail levels and between runs.
- **Leftover error** is how far the painting is from the picture it was made from: the root-mean-square difference on a scale of 0 to 255, averaged over the pictures done so far. **Lower is better.** 0 would be a perfect copy.
- **Time left** is an estimate from the speed so far.

## Screen Sleep

Converting is quickest when the Xbox does nothing else. With **Screen Sleep** on (the default), the TV shows one dim still screen while pictures are converting, and after that **nothing is drawn at all**. The graphics chip puts everything into painting.

- Press any controller button to wake the screen for 15 seconds. The press that wakes the screen does nothing else, so a sleepy press can never stop a conversion by accident.
- The screen wakes by itself when converting ends, or when something needs your attention.
- Switch it off on the phone (Settings), on the TV (Settings, or the Y button on the Convert screen).
- Progress is still shown on the phone page the whole time.

## The Painter

The Painter is a small brain that learns **how paintings are made**: it looks at a half-finished painting and decides which brush stroke comes next. Once it has learned enough it can **dream** (invent pictures from nothing) and do **image to image** (carry on from the first part of one of your paintings and paint new versions). Everything it makes is an ordinary card, so its pictures appear in the Gallery like any other, with a "Dreamed" or "Image to image" label, and can be replayed stroke by stroke and downloaded.

This first part is deliberately small and plain:

- It learns only from **simple shapes**: discs, ovals, bars, triangles and rings on a flat or gradient background. The graphics chip makes these shape pictures on the console itself (as cards at the Low detail level) and keeps them as the Painter's school books. It does not learn from your pictures yet.
- It paints on a canvas of **64 by 64 pixels**.
- **Dreams from this version look abstract.** A brain that has only seen shapes can only dream shapes and colours. They are meant to show that it is learning, not to be beautiful. Making them better is what the next parts are for.

How to use it (phone: the **Painter** tab; TV: the **Painter** screen):

1. **Make shape pictures.** Pick how many to have (1,000, 3,000, 6,000 or 12,000) and start. The chip makes them in groups and keeps them, so you can stop and carry on later; starting again only makes the missing ones.
2. **Let it learn.** Pick for how long (10 minutes, 30 minutes, 1 hour, 3 hours, or until you stop it) and start. The Painter studies the shape pictures again and again. The phone shows how many steps it has done, the **learning score** (lower is better) with a chart, and a second score measured on shape pictures that were **kept back** from learning ("pictures it never saw"), which shows real learning and not just remembering. What it learned is saved every minute and a half and again when you stop, so stopping never loses much.
3. **Dream pictures.** Pick how many (3, 6, 12 or 24) and how **creative** it should be (low is calm, high is wild; 65 % is a good start) and start. The pictures are saved in the Gallery.
4. **Image to image.** Open any picture in the Gallery and press **Image to image** (on the TV: open the picture with A and press Y). The Painter keeps the first part of that picture's strokes, the big soft ones that set the colours and shapes (you choose how much, from 0 % to 90 %, never more than 450 strokes), and paints new versions from there.

The Painter and the converter **take turns** on the graphics chip. While the Painter works, Convert is switched off and says so; while pictures are converting, the Painter waits. Press **Stop** (phone) or **X** (TV) to end a Painter job: what it made or learned so far is kept. At the bottom of the Painter tab, **Start over** has two buttons: *Forget what it learned* (the shape pictures and the pictures it made stay) and *Delete the shape pictures* (what it learned stays).

For the curious: the brain has about 390,000 numbers. Its heavy part (a small stack of convolutions) runs on the graphics chip when learning, its two small heads (which cell comes next, and the 12 dials of the stroke) run on the processor. Before learning on the chip it checks the chip's answers against the processor's; if they do not agree, or the chip programs are not there, it learns on the processor instead, which is slower, and the Painter tab says so under "How it is learning".

## The phone page

| Tab | What it is for |
| --- | --- |
| **Convert** | Pick the detail level, start and stop, and watch the picture being converted: the original on the left and the painting so far on the right, with progress, strokes per second, leftover error and time left. **Convert them all again** redoes every picture. |
| **Gallery** | Every finished picture (and every picture the Painter made, marked Dreamed or Image to image), original and painting side by side (the painting is drawn at 384 pixels so that the brush strokes show; there are buttons to show one detail level when there is more than one). Tap one to look closer: compare side by side or with a slider that wipes between the original and the painting, choose how big the painting is drawn (Sharper, 384 pixels, is the default), and **watch it being painted** with a slider (the painting after the first n strokes) or the **Replay** button. **Download 1080p picture** saves a 1080 by 1080 PNG; **Download card file** saves the card itself (the dials). **Image to image** asks the Painter for new versions of it. Delete one, or all of them. |
| **Pictures** | Add as many pictures as you like (up to **100,000**, as long as the Xbox has room), or a zip file of them. Each picture is fitted to 128 by 128 pixels on your phone before it is sent, so big photos are fine. Choose between cropping the edges and squashing the whole picture, and how small pictures are enlarged (pixel art can stay crisp). Select and remove pictures, or remove them all. |
| **Painter** | Make shape pictures, let the Painter learn, dream pictures (see "The Painter"). Shows what it is doing, its learning score with a chart, how fast it learns, the newest pictures it made, and the "Start over" buttons. |
| **Settings** | Detail level, Screen Sleep, skipping pictures that are already finished, the random seed, the thinnest stroke, how small pictures are enlarged, and for the curious the number of candidate strokes and tuning rounds. Every setting explains itself, and **Reset** puts the recommended values back. It also shows the version, the address, whether the graphics chip passed its self-test, a button to run the self-test again, and the activity log. |

## The TV screen and controller

| Button | What it does |
| --- | --- |
| **LB / RB** | Switch between Convert, Gallery, Painter, Settings and Phone |
| **Menu** | Go to Settings |
| **View** | Show the Phone address and code, and go back to Convert. In the big view and in a question it goes back, like B |
| **A** | Convert: start or stop. Gallery: open the big view. Big view: **replay** the painting stroke by stroke, pause it, carry on, or (when it has finished) show it again. Painter and Settings: change the row (on the Painter's first three rows, A starts the job) |
| **Up / Down** | Big view: scrub the replay forward or back (2 % of the strokes at a time, which pauses it) |
| **Left / Right** | Convert: change the detail level (only while nothing is converting). Big view: previous / next picture. Settings: change a value |
| **X** | Convert: convert everything again. Gallery and big view: delete the picture. Painter: stop what the Painter is doing |
| **Y** | Convert and Painter: switch Screen Sleep on or off. Big view: **Image to image** (new versions of this picture, made by the Painter) |
| **B** | Back / cancel. In the big view: close it. The Xbox normally closes an app when B is pressed; this app tells it to leave B alone, so B never leaves the app (the Xbox button does) |
| **D-pad or left stick** | Move around |

## Where things are saved

Everything (pictures, finished cards, settings) is kept in the app's own storage on the Xbox, so it is still there the next time you open the app and after an update. It is deleted if you uninstall the app.

- Pictures: about 48 KB each, so 100,000 pictures take about 4.9 GB. The app keeps about half a gigabyte of the Xbox's storage free: when less than that is left, new pictures are refused with a clear message instead of filling the console up.
- Cards: 3 + 12 bytes per stroke, so even 6,000 strokes is only about 72 KB per picture. Paintings made from them (the big view, replay frames and the 1080p picture) are painted when asked for and are not stored.
- The Painter keeps its shape pictures in one file (each is a card of at most 500 strokes, so 12,000 of them are well under 100 MB) and its brain in another (about 4.7 MB: the numbers it learned plus what it needs to carry on learning). Both are written safely (to a temporary file first), so a power cut never leaves half a file. The pictures it dreams are ordinary cards in the Gallery.
- The app keeps the pictures you added to the older training version of this app. Brains and snapshots that the older version saved are left alone and are not used by this version.

## Good to know (honest limits)

- **The Painter is new and has not been tried on a real Xbox yet.** Its chip programs (`Painter.hlsl`) can only be compiled by GitHub's build, and how fast it learns on the real console is not known: the tests here run it on a software stand-in, which proves the numbers are right, not how fast it is. The Painter tab shows the real speed ("examples per second", "steps per second", "chip waiting") as soon as it learns. If the Painter's chip programs cannot be compiled or loaded, the converter is not affected: the Painter learns on the processor instead and says so.
- **Dreams from part 1 are abstract.** The Painter has only studied simple shapes. Whether it learns well at all is shown by the learning score going down, and by the second score on shape pictures it never saw.
- **The Painter and the converter never work at the same time.** One job at a time, and the screen can rest (Screen Sleep) while the Painter makes shape pictures or learns, as it does while converting.
- **The Painter's image to image keeps at most 450 strokes** of the picture it starts from (it learned on pictures of about 500 strokes), however many strokes the card has.
- **The 1080p picture shows smooth strokes, not new detail.** A card is made at its working size (64, 96 or 128 pixels). The 1080p picture draws those same strokes larger and smoothly; it cannot show anything the card does not hold. It is a PNG of about 3.5 MB.
- **Paintings are drawn when you ask.** The big view, every replay frame and the 1080p picture are painted by the Xbox's processor from the card's dials, one big picture at a time. This takes a fraction of a second in the tests here, which is not Xbox speed, so on the console a replay on the phone may step a little less smoothly than on the TV.
- **The live view while converting is a second painting.** The chip's own canvas is only 64 to 128 pixels, so the phone and the TV show the same picture painted again from its dials at 384 pixels. It is built from the strokes so far. It costs the converter a little time per update, and only while a screen is looking. The converter times every update and waits nine times as long before the next one, so the sharper live view never takes more than about a tenth of its time.
- **The graphics chip is required.** Before the app trusts the chip it runs a self-test of five checks (every program gives the right answer, the stroke scores match the processor's, the same input gives the same dials twice, and so on). If the chip is missing or fails the test, the Convert screen says so and nothing is converted. There is no slower processor path.
- **Pictures are painted in batches.** Several pictures (up to 32, as many as fit in about 512 MB of chip memory) are painted at the same time, because that is much faster than one by one. The cards of a batch are saved when the whole batch is finished. If converting stops in the middle of a batch (you press Stop, the app is put to sleep, the chip is reset), that batch is not kept and its pictures are converted again next time; every batch that was finished stays. The Convert screen shows which batch is running.
- **If the chip is reset by the system** (it can happen when the Xbox sleeps or a driver resets), the app rebuilds the chip and carries on with the pictures that are left.
- **If you switch to another app**, the Xbox pauses this one. The app stops converting cleanly and carries on when you come back.
- **The numbers in the automated tests are not Xbox speed.** The tests here run the chip programs on a software stand-in, so they prove the answers are right, not how fast the real console is. The real speed is what **Speed** shows on your Xbox.
- **Why not a blurred aim?** The first two flights could aim at blurred copies of the picture. Tests on real photos showed this left clearly more error in the end, so every flight aims at the sharp picture.
- **Candidates and tuning rounds** are set to 64 and 3. Raising the candidates to 128 gave roughly 7 % less leftover error in the same tests at a higher cost per stroke. If the real speed on your Xbox leaves room, this can be raised in a later version (or here under Settings).
- The phone page has no password. Anyone on the same Wi-Fi who knows the address can open it, so use it on a network you trust.
- Very large collections (thousands of pictures) take a while to send. Keep the phone screen on until the upload says it is done.
- Every stored picture is checked when the app starts, so a very big set makes the start slower. The loading screen says so.
- The Xbox gives apps more memory and graphics power when it treats them as games. In Developer Mode, open the Device Portal, go to Preference Settings and turn on "Treat UWP apps as games by default", then start the app again.
- For long runs the app asks the system not to dim the display or put the console to sleep while pictures are converting. If your console still turns itself off, open the console's power settings and set "Turn off after" to "Don't turn off automatically".

## If something goes wrong

- **The page does not open:** the phone and the Xbox must be on the same Wi-Fi, and the app must be open on the TV. The page tries again by itself.
- **The page says it cannot reach the Xbox:** wake the Xbox, open the app, wait a few seconds.
- **The Convert screen says the graphics chip is not ready:** open Settings and run the self-test again. The activity log (Settings, at the bottom of the phone page) shows each of the five checks.
- **The TV stays dim:** that is Screen Sleep. Press any button.
- **Activity log:** the phone page's Settings tab has a button that downloads the activity log (including any crash notes). Send it to whoever helps you.

## For developers

- Built by GitHub Actions (`.github/workflows/build-xbox.yml`, windows-2022, Visual Studio 2022, C++20, UWP / Xbox). The workflow copies the files below into `xbox-uwp/src`, compiles the 11 chip programs of `Strokes.hlsl` (27 constants, including `gMinWidth`, the thinnest stroke) and the 6 of `Painter.hlsl` with `fxc`, bakes a safety-net copy into `ShaderBlobs.h`, packs them into the app, and produces a signed `.msix`. The converter's 11 programs are required (the build stops if one does not compile). The Painter's 6 are optional: one that does not compile is left out with a warning in the run, the build goes on, and the Painter learns on the processor (`GpuCore` loads them as optional programs, see `PainterKernelsReady`). The lists of programs in the workflow, in `GpuCore.cpp`, in `App.vcxproj` and in the two shader files are kept equal by `tools/consistency_check.py` in the test folder.
- `StrokeCodec.*` is the dial table (the card format, the processor painter and scorer, and `Replay`, which paints a card in steps for the replays). `GpuCore.*` is the chip plumbing (D3D12 compute, a dedicated compute queue, hang detection). `Converter.*` is the three flights and the self-test (and `ReadCardPrefix`, which reads the strokes made so far for the live view). `StrokeStore.*` keeps the finished cards (one small file per card, written atomically, found again after a restart by a key made from the picture and every setting that changes the result). `Dataset.*` keeps the pictures. `PainterData.*` is the Painter's data (compact cards without empty strokes, the shape picture maker, the card pack file). `PainterNet.*` is the Painter's brain on the processor (the 64 by 64 canvas cut into 16 by 16 cells, a trunk of one 1 by 1 and three dilated 3 by 3 convolution layers with shortcuts, a WHERE head and a DIAL head, Adam, dreaming, the model file). `PainterGpu.*` with `Painter.hlsl` runs the trunk's forward and backward pass on the chip (six programs, bound through the same root signature as the converter's). `PainterService.*` runs the Painter's jobs one at a time on its own thread (shape pictures, learning with checkpoints, dreams, image to image) and shares the chip with the converter through one mutex. `AppCore.*` ties it together and is the only thing the web page and the TV screen talk to (`PaintedPicture(cardId, size, out, strokes)` paints any card at 16 to 1080 pixels, with an optional first-n-strokes limit).
- `HttpServer.*`, `WebApi.*`, `WebHost.*` are the phone page's server. `WebUiAssets.h` is the phone page as a byte array (generated from `web/` by `web/build_web.py`). `TvUi.*` decides what the TV shows (and the Screen Sleep rules); `GamepadUI.*` and `Main.cpp` draw it and read the controller. `WebBridge.*` holds the few Windows-only helpers.
- Start-up order (`Main.cpp`): the core and its log hooks, the memory allowance (only logged), the graphics device and TV drawing, the splash and the core start, the phone page, the graphics chip and its self-test, then the TV screens and the main loop. While the screen sleeps the main loop makes no draw calls; it checks twice a second that the graphics device is still there.
- The phone page uses the fonts Bricolage Grotesque and Lora under the SIL Open Font License; see `THIRD_PARTY_FONTS.txt`.
- Everything except the Windows-only files is compiled and tested natively on Linux (address, undefined-behaviour and thread checkers, a real browser against the real server). The chip code (`GpuCore.cpp`, `Converter.cpp` with `Strokes.hlsl`, `PainterGpu.cpp` with `Painter.hlsl`) is run in tests on a software graphics chip that executes the very same shader text and checks it against the processor painter and against the rules of the D3D12 API (buffer states, barriers, ranges). The Windows-only files and the real shader compilation are only done by the GitHub workflow.
