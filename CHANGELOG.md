# Changelog

## 1.1.0

### Added
- Small map in the corner of towns and dungeons: doors, shops, inns, save points, people to talk to, the next step of the story (star) and open side quests (exclamation mark). Switch it off in the game's Config.
- Text Auto-Advance: dialogue goes on by itself once a voice line ends or there was time to read the text. It is on by default; switch it in the game's Config. Choices always wait for you.
- Retry after a lost battle: fight it again at once, with everything as it was when it began. Load Game and Title Screen are there too.
- Goal: a small tag in the camp menu names the place where the story goes next.
- Movies in the Library's Extras: watch the story's movies you have already seen again, from towns and dungeons.
- Encounters in the game's Config: turn it off and enemies start no battle when they touch you, also on the world map. Story battles still take place.
- Mouse support: put a mouse button on any control, and turn the camera on the world map with the mouse. The mouse camera is off by default; switch it on in Controls (#62).
- RecompLauncher support: choose your USA or Japanese disc image once and the game starts directly from there. Game settings, cloud saves, achievements and updates work from RecompLauncher too.
- 16:10 widescreen, for the Steam Deck and other 16:10 screens.
- Victory subtitles stay on a dark strip above the results, with the face of the character who speaks.
- More screen and graphics settings in the in-game panel (F1).
- Fast-forward can be put on two gamepad buttons pressed together, for example L3 + R3.
- A short tip while a save loads.
- The title menu has New Game+, Sound Test and Game Record under Extras.
- The game keeps a log in the logs folder when it is started without the launcher, also from Steam.

### Changed
- More of the menus is in HD: the large item pictures, the Status page's portraits, page titles, the shop's ribbon and signs, small lines, stamps and the direction pad icon.
- The Library's World Map page is in HD: the place photos, the map and its marks. In widescreen it reaches the edge of the screen.
- Quest and achievement notices and the skip prompt have a new look: white text on a dark strip.
- The autosave icon is now in the top-left corner, and the autosave notice at the start has a new look.
- "No encounters" moved from the launcher's Cheats page to the game's Config, and it no longer turns achievements off. Your choice is kept.
- With AI textures on, the game sets up its texture upscaling right at the start. This may avoid a crash some players had with on-screen displays such as RivaTuner.

### Fixed
- Steam Deck: the game starts in full screen in Gaming Mode. F11 or the panel (F1) switches to a window (#57).
- A pink tint over the whole picture with Native Vulkan on some AMD cards (#59).
- Shafts of light, as in the forest at night, are smooth now and no longer made of squares (#60).
- Popping sound on audio devices set to 96000 Hz or higher (#63).
- Wide view: a character in Baticul's abandoned factory no longer shows before the scene begins (#58).
- Wide view: the garden beside Luke's room and other rooms no longer shows for a moment when you leave through a door (#44).
- Wide view: the view of Luke through his window in the opening no longer shows a piece of empty ground (#50).
- The world map could stay at 30 FPS for a while after leaving a town.
- "Side quest here" shows once when you enter a town or dungeon, not again in every area of it.
- The pictures on the launcher's Saves page no longer disappear when you go to another page and back.

## 1.0.0

### Added
- HD text in the whole game: dialogue, menus, skits, place names and battle subtitles. Japanese letters stay as they were.
- HD battles: the damage numbers, arte names, HP/TP boxes and the results screen.
- HD menus: frames, icons, tabs, page titles, HP and TP bars, the party's photo frames and the title screen's words.
- With AI textures, the battle cards, the Magic Lens card, the party's portraits and photos, the dialogue name plate and the
  shop drawing are in HD too, and an area you enter is in HD as soon as it appears.
- Characters cast a shadow in their own shape in towns and dungeons.
- On Unknown and Chaos, the characters the computer plays fight smarter: they heal sooner, use weaknesses, run out of the way
  of spells and link longer combos. What you set under Strategy still comes first.
- Library > Extras has an "Achievements" tab that shows what each one asks for and how far you are.
- Started from RecompLauncher, the game also tells it which achievements you earn (#54).
- Fast-forward can be put on any key or gamepad button, to hold or to switch on and off (#46).
- Controls page: "Stick dead zone". With "Small", characters react to a lighter push of the left stick (#47).
- Cheats page: "Item limit 99" lets you carry up to 99 of each item (#52).

### Changed
- Chaos is harder: enemies have more health and TP, hit harder and take less damage.
- Fast-forward is faster in towns and dungeons at 60 FPS.
- World map: the small map in the corner and its compass are in HD. With AI textures, its land and the ground under the towns
  are in HD too.
- If the game has to stop because of an error, the launcher now says so instead of just closing (#49).

### Fixed
- Wide view: the sky fills the whole view from Luke's window in the opening scene (#50).
- Wide view: in some rooms, such as the corridors of Luke's home, the scenery outside no longer shows beside the room (#44).
- Wide view: the desert oasis and the desert at the Zao Ruins are no longer covered by a grid (#48).
- Pictures no longer look torn while the screen fades when you enter or leave an area (#45).
- Title screen: the dark walls of the library no longer show steps and blocks of colour (#43).
- Towns such as Grand Chokmah are back at 60 FPS almost right away when you return to them.
- World map: the main quest star stands closer to its town, and the quest marks no longer change sides as you come closer.
- Texture packs: textures no longer flicker when a pack is too large for the memory limit.
- The large character picture on the Status page is in HD at lower resolution scales too.
- The game no longer closes after the credits with some edited discs (#49).
- Buttons pressed while the game is frozen no longer change settings unseen (#49).

## 0.9.0 - 2026-12-27

### Added
- Achievements: 52 of them, for the story, battles, the party, side quests and collecting, with their own page in the launcher.
  Your old saves count for most of them. Nothing is earned while cheats or multipliers are on.
- "Chaos", a fifth battle difficulty above Unknown: enemies have far more health, hit harder and attack more often, and a won
  fight gives more EXP and Grade. It is in the game's own Config wherever Unknown is offered.
- The controls can be changed while you play: the F1 panel has a Controls tab for the gamepad and the keyboard (#39).
- The launcher can be used with a gamepad: D-pad or left stick to move, A to choose, B to go back, LB and RB to change the page.
- Two new launcher themes: "The Abyss" looks like the game's own camp menu, and "Yulia's Score" gives every page the colour of
  its own fonon. The F1 panel follows them.
- You can choose which battle voices get subtitles: only Mystic Artes and what is said after a won battle, all of them, or none.
  The first one is the default now (#35).
- The quick character switch can use one D-pad direction per character: L2 + up, right, down or left (#12).
- The volume of the animated movies can be set in the game's own Config and in the F1 panel (#11).
- The icon that turns while the game saves by itself can be switched off (#36).

### Changed
- 60 FPS in towns and dungeons is on by default now, on the world map too. A place that is too heavy for your PC goes back to
  30. If you switched it off yourself, it stays off.
- 60 FPS holds in more places: on the world map, on foot and in the Albiore, in Grand Chokmah, St. Binah, Belkend and
  the casino of Keterburg, and in crowded battles.
- A place that was too heavy only for a moment goes back to 60 by itself.
- Frame rates above 60 ask less of the PC, and movement is smoother where the game is busy.
- AI textures: the title screen and the ground of the world map are sharpened too. The launcher prepares this once, at the
  first start after the update.
- AI textures appear sooner, and the picture no longer stops for a moment when many new ones arrive.
- The camera shakes only half as much in battle. For the original shake write `SoftShake=0` under `[Game]` in toa.ini.
- The markers on the world map are small pins now that stand close to their town.
- The launcher's Settings page has tabs: Screen, Graphics, Game and Sound.
- The Native Vulkan renderer always smooths edges now and leaves text and menus sharp. Its switch is gone.
- Continue and New Game+ are always on the title screen now. Their switch is gone.
- The save icon is a small turning fonstone, and the battle subtitles are a little smaller.

### Fixed
- Going through a door could drop the party into an endless fall or leave it stuck, when the game was saving by itself at just
  that moment (#41).
- The game could stop when you lost a battle while an enemy was casting a spell (US version).
- Small pops in the sound on some PCs.
- World map: the camera, the Albiore and the enemies move at their right speed, above all at 60 FPS, and no longer jump ahead
  now and then (#20).
- 60 FPS in towns and dungeons: water, other moving textures and people who walk a route no longer run twice as fast.
- The picture no longer stops for a moment right after loading a save state.
- Widescreen: the change into and out of a battle fills the whole screen (#40).
- Movies from an undubbed or translated disc no longer show black bars or play in a small box (#33).
- The skit "Poor Thing" can be seen now. A mistake in the original game kept it from ever appearing (#34).
- After a Mystic Arte with its extension, Mystic Cage and Innocent Shine can be cast again in the same fight. The original game
  locked them until the fight ended (#11).
- SELECT + START opens the port settings also with a second controller connected.
- AI textures: some battle and event textures were prepared wrongly and had to be made again while you played.
- Launcher on Windows: it no longer stays an empty or frozen window when its page stops answering.
- Launcher on Linux: it could crash at the start, and the Controls page did not see the gamepad.
- Launcher: pale texts in the Light and Dark themes are easier to read.
- Japanese version: with 60 FPS on, the pause after meeting an enemy on the world map ended too soon.

## 0.8.0 - 2026-12-23

### Added
- Dialogue log: press SELECT (or F6) during a message or a skit to read the last 200 lines again, answers included. The scene
  waits while you read. It is also in the camp menu under Library, Extras, Log (#11).
- Extras in the camp menu's Library: play the skits you have already seen again, and listen to the game's own music (#11).
- Side quests: the list in the Port panel (F1) covers 77 side quests instead of 16, part by part, with the town of the next
  part. The List row switches between the open ones, the ones that go on later and the closed ones.
- World map: a small "!" beside a town or dungeon you have found means a side quest is open there, an orange one that it is
  about to close, and a white star shows where the story goes next. Both can be switched off in the F1 panel (#11).
- 3440x1440 as its own widescreen choice (thanks to Slackjaw1431).
- The mouse pointer hides after three seconds without movement and comes back when you move or click the mouse (#32).
- Japanese disc: battle subtitles in romaji, autosave and Continue, side-quest markers, the dialogue log and Extras, New
  Game+ from the start, 21:9 and 32:9, an even 60 in battles above 60 FPS, the L2 options, "No encounters" and the EXP, Gald
  and arte usage multipliers. It runs on macOS too now (experimental).

### Changed
- 60 FPS in towns and dungeons: heavy places need much less from your PC. With a GTX 1650 at Scale 3, Engeve and the plaza of
  Grand Chokmah now hold 60 most of the time. The game measures each place and moves part of the 3D work to the graphics
  card where that helps.
- A place that is still too heavy goes back to 30 after about ten seconds instead of running in slow motion, and looks
  smoother there than before (the picture comes about 5 to 15 ms later).
- AI textures with anisotropic filtering cost the graphics card 2 to 8 ms less per picture (GTX 1650 at 1080p).
- The picture stays smoother while the game still prepares its sharper textures. In demanding places they take longer to
  appear.
- Skits fill the whole width at 21:9, 3440x1440 and 32:9 (thanks to Slackjaw1431).
- Battle subtitles fade in and out softly and are a little smaller (#11). A caption goes after 4 seconds even when the voice
  goes on, for example during Tear's fonic hymns (#15).
- PCSX2 GS renderer (Windows): movies no longer show the black bars stored inside them. The ending keeps its bars (#33).
- The AI texture cache may now take 4 GB at Scale 3 and 8 GB from Scale 4 on, if the drive has room. A size you chose stays.
- Building on Windows: the native renderer can be built there too, with a dxc.exe of your own (thanks to Slackjaw1431).

### Fixed
- One very demanding scene could make the game slow for the rest of the session, for example the fountains of Grand Chokmah.
- Loading a save state at 60 FPS no longer leaves the old picture on the screen for as long as you had played since saving.
- G-Sync / FreeSync screens: the game could run up to 1.5 % too slow or too fast, seen as about 59 FPS at a set 60, and the
  sound could break up.
- AI textures at Scale 3: walls and floors no longer show a different part of their texture on some graphics cards, for
  example at the inn in Daath.
- The picture no longer flashes dark for an instant, for example on the world map after boarding the Albiore.
- The fountains of Grand Chokmah show water again instead of white squares.
- 60 FPS in towns and dungeons: the party stays on the lifts and cable cars of Baticul and Akzeriuth (#29), places like
  Tataroo Valley no longer drop to 30 although the PC has power to spare, and battles no longer stop for a moment about every
  ten seconds.
- After an update, the first demanding place no longer stops the game for a third of a second. The first start takes about a
  second longer instead.
- Texture packs that store transparency from 0 to 255, or none at all, no longer look washed out or see-through (#29, thanks
  to Slackjaw1431).
- Battle: the thin streaks that fly off when a hit lands are drawn now.
- Most of the small black dots along the seams of the ground above 60 FPS are gone.
- Wide view: the logos before the opening movie and skits with several portraits keep their shape, and thin strokes of
  letters and menu lines no longer drop out (thanks to Slackjaw1431).
- Side-quest markers: several quests showed as open, closed or missed at the wrong time, among them the St. Binah medicine
  shop, the Fanzine, Tear's Pendant, Jewel of Gardios and King's Portrait.
- Characters and scenery no longer stay missing when the graphics renderer fails and the game switches to its built-in one.
- Texture preparation stops when the drive is full instead of starting over every time, the launcher says so when it cannot
  write to the texture folder, and the cache keeps room for what you see while playing.
- The FPS bar shows the GPU time with 60 FPS in towns and dungeons off too.
- Japanese disc: less CPU work everywhere, and party members no longer get stuck walking in place at 60 FPS.

## 0.7.0 - 2026-12-21

### Added
- Side-quest markers: the Port panel (F1) has a new Side quests tab, and a short note tells you when a side quest opens
  or is about to close (Off / Missable only / All).
- The Port panel also has new Audio and Game tabs: change the music, sound effect and voice volume while you play, and
  turn Quick character switch, Title menu extras, Second artes page and Skip intro on or off (the last two from the next
  start).
- Battle subtitles: lines at the start of a fight, fonic arte chants, FOF changes, Mystic Artes, short talks and victory
  lines now show their words on screen in English (#11, #15).

### Changed
- The autosave notice now shows every time you start the game with Autosave on, and closes by itself after two seconds.
- Skip cutscenes: a skipped scene now reaches its end sooner, about one to one and a half seconds faster, so a skip
  takes about two seconds instead of three.
- With 60 FPS in towns and dungeons turned on, the game drops back to 30 FPS less often when a conversation starts or
  ends.
- With 60 FPS in towns and dungeons turned on, a short drop to 30 no longer looks choppy: in-between frames keep the
  picture smooth.
- Movies look sharper and cleaner: they are upscaled with Anime4K on the native renderer (Vulkan).
- New Game+: Very Hard and Unknown can now be picked in the Config menu from the start, in a New Game+ started after
  this update.
- The native renderer (Vulkan) spends less CPU time building each picture, so busy places such as Grand Chokmah
  keep a steadier frame rate at high FPS settings.
- High frame rates (native renderer, Vulkan): far fewer in-between frames are dropped outside battles, so walking
  around towns and fields looks smoother (up to 144 pictures per second on a 144 Hz screen), and each picture reaches
  the screen sooner after your input. Battles run at the game's own 60 frames per second without in-between frames,
  with less input delay than before.
- In-between frames (high frame rates) cost less CPU and GPU: the wait before each one now sleeps instead of
  spinning, and the window is no longer cleared to black when the picture fills it.

### Fixed
- With 60 FPS in towns and dungeons turned on, a short sound hiccup (seen with some USB headsets) no longer drops the
  game to 30 for the rest of the map, and after a short slowdown it comes back to 60 within a few seconds (#20).
- With 60 FPS in towns and dungeons turned on, a character no longer runs on the spot in some cutscenes (for example
  Mieu's), which kept the scene from going on.
- Continue after an autosave made at the start of a cutscene or battle no longer puts Luke in the wrong spot (for
  example falling out of the map in Baticul) (#29).
- The game no longer closes when an autosave happens right before the Behemoth battle in Inista Marsh, or right after
  the Albiore's first flight scene (#25).
- Saving and loading no longer fail or close the game when the game's folder has letters outside English in its
  path (for example an accented Windows user name).
- Skipping a movie (Start, or holding Triangle) no longer makes its last picture shrink to a small box with black
  bars for a moment: it stays full screen until the game shows its own picture.
- With 60 FPS in towns and dungeons on, the Albiore no longer flies, turns, speeds up and slows down twice as fast on
  the world map.
- Battle camera cuts (for example during Mystic Artes) no longer flash a picture without the caption, hit counter or
  banner on the Vulkan renderer.
- Launcher settings now take effect even when toa.ini has the same section twice (for example after editing it by
  hand).
- Skits (Select button) no longer look stretched on ultrawide screens: with Widescreen set to 21:9 or 32:9 they are
  shown at 16:9 with black bars at the sides. Field, battles and menus keep the full wide view (#24).

## 0.6.1 - 2026-12-20

### Changed
- 60 FPS in towns and dungeons is now a switch in the launcher (Settings, Screen card) and is off by default. It is
  experimental: it can make the game crash in some situations. Turn it on there if you want it back (#25).

### Fixed
- The game no longer crashes when you alt-tab or minimize it with the frame rate above 60 (#14).
- Fixed a shader problem in the native renderer that could garble pictures on some AMD graphics cards.
- Windows: importing a texture pack no longer closes the launcher with an error (#27).
- Importing a texture pack folder or zip copied straight from PCSX2 (with replacements and dumps folders) now imports
  only the replacements, not the dumps or loose files.
- Texture pack import errors now show file and folder names with accents or Japanese letters as they are, not as "??".
- With the wide view on, parts of the camp menu and the save / load screens no longer flash at the old 4:3 place for a
  frame (#26).

## 0.6.0 - 2026-12-19

### Added
- Skip cutscenes: hold Triangle for 2 seconds in a cutscene or movie. A ring fills while you hold it, then the
  game moves on to the end of the scene. Letting go early cancels it. Choices and battles still wait for you.
- Cheats page: multipliers for experience, Gald and arte usage in battle, from 1x to 16x. All are off (1x) until you
  change them. USA disc only.
- Cheats page: "No encounters" switch, off by default. Ordinary enemies in towns and dungeons no longer start a battle
  when they touch you; story and boss battles still do. They can still stand in your way, and the world map is not
  covered yet. USA disc only.
- Autosave: the game saves by itself after you enter a new area (at most once every 2 minutes) and right before a
  cutscene or a boss fight, in its own save, No. 50. There is one autosave for all playthroughs. If you already have a
  save of your own in No. 50, it is left alone and autosave stays off. It is also off with `SaveFormat=card`. While
  No. 50 holds the autosave, the game's Save and Load lists show it as "50 Auto", the Load list draws an "AUTO" stamp
  across its party panel, and the launcher's Saves page marks it "Autosave". While it writes, the save icon turns in the
  bottom-right corner. At the first start with autosave on, a notice says the game autosaves and asks you not to close
  it while the save icon shows; once you close it, it does not come back (native and PCSX2 GS renderers). USA disc only.
- New title menu: Continue loads the autosave, Load Game (the game's own Continue) opens the list of saves, and New
  Game+ starts a fresh game with 10,000 Grade to spend in the Grade Shop first. It does not carry anything over from a
  finished save. USA disc only.
- Second artes page: press L3 in the artes menu for a second set of artes and shortcuts for each character, and hold L1
  in battle to use it. Off by default, in Settings > Game. USA disc only.
- Quick character switch: in battle, hold L2 and press left or right on the D-pad to play as another party member. You
  need the Moon Selector, as in the battle menu. Off by default, in Settings > Game. USA disc only.
- Sound: separate volume sliders for music, sound effects, voices and movies, in Settings > Sound. All are at 100 by
  default, so nothing sounds different until you change them.
- Import your PCSX2 saves: Saves > Import PCSX2 saves takes a memory card file (.ps2), a .psu save or a save folder and
  copies the saves of this game in. Nothing you have is replaced: if a save number is taken, the import gets a free one.

### Changed
- macOS: uses the same faster rendering settings as Windows and Linux.
- Towns need less of the graphics card, most of all at Scale 3 and above (Native renderer).

### Fixed
- Launcher: in a small window the update notice and "In game" at the bottom of the menu were cut off.
- Linux: the launcher did not start on systems set to a language with a decimal comma, such as Brazilian Portuguese or
  German.
- Linux: "Back up now" on the launcher's Saves page always failed.
- The launcher's Saves page now numbers your saves like the game does, starting at 1.
- Characters in towns, dungeons and their cutscenes could move at double speed after a few seconds, for example when
  Tear enters the manor at the start of the game.
- At 60 frames, characters changed from one movement to the next twice as fast as they should.
- At 60 frames, smoke, water and other small effects could fly or fall too fast or too slowly, and pictures that fade
  in during a scene appeared four times too fast.
- If the game closes or the PC loses power while you are saving, your save is no longer lost or damaged: the new save
  replaces the old one only once it is complete.
- The glow around bright areas, such as on the title screen, is as wide as it should be again at Scale 2 and above; before,
  it was too narrow and showed only on one side. On macOS edges are also smoother at these scales.
- The anime and story movies fill the screen: the black bars stored inside them are cut off, and with Widescreen on the
  picture is no longer stretched flat. The ending keeps its bars, because the staff roll uses the whole picture. With
  the `pcsx2` renderer the shape is right but the bars stay.
- Steam Deck and other AMD graphics: with the Vulkan renderer the movies showed only a strip at the left edge of the
  screen.
- Linux: the launcher could stay on an empty page and then say "The launcher did not answer" when its page was slow to
  finish loading.
- Widescreen: labels the game keeps hidden off the screen in battle, such as "Default" on the left and the enemy's name at
  the top right, no longer show at the edges of the picture.
- Frame rate "No limit" (Native renderer) showed only about 60 pictures a second; it now shows as many as Auto on your
  monitor.
- A frame rate set higher than the monitor can show, such as 120 on a 60 Hz screen, no longer drops the picture to about
  30 frames a second on slower graphics.
- Sheridan: the hangar scene after the Albiore returns could stand still for good when the party walks to the lift (the
  music kept playing). It now plays to the end, and a save state made while it stood still now plays on too.
- Frame rates above 60 (Native renderer): after a busy moment, such as a big battle, the game could stay about a tenth
  of a second behind your input and lose the in-between pictures until you left the scene. It now catches up right away.

## 0.5.0 - 2026-12-15

### Added
- Japanese disc (experimental, Windows and Linux): choose a disc image of the Japanese release (SLPS-25586) in the
  launcher and play it with its own saves. 11 of the built-in cheats work on it; your own .pnach files must be made
  for the Japanese disc (AA5EC3A3).
- Widescreen (experimental): see more of the world on 16:9, 21:9 and 32:9 screens, with menus at their normal size.
  Turn it on in Settings > Screen. The Japanese disc has 16:9 only for now.
- In-game settings: press F1, or hold SELECT + START for a second, to change settings without leaving the game.
- Mac: the launcher now has the Cheats page too.

### Changed
- Updating from 0.4.0 on Windows: the launcher's "Update now" button won't work this one time. Download 0.5.0 from
  the release page and unzip it over your game folder. Your saves, settings and texture packs will stay, and the
  button will work again for the next update.
- Smoother above 60 fps on Windows and Linux (Native renderer): the frame rate stays at the rate you chose, with
  evenly spaced frames, and the FPS counter shows the frames you really see. In exchange, the picture can reach the
  screen a few milliseconds later.
- Busy towns are smoother above 60 fps: frames that used to be dropped now reach the screen.
- At 60 fps, AI texture upscaling finishes about four times as many textures per minute.
- The "No limit" frame rate now gets the same smoothness settings as 120 and 144.
- Sound mixing needs less CPU time.

### Fixed
- On Windows, the game now runs on processors without AVX2 (Intel and AMD from 2011 on). A processor without AVX gets
  a clear message instead of a crash.
- Undubbed images: skits now play their Japanese voices, and switching between the USA disc and an undubbed image in
  the launcher now updates the game files.
- Between the Katsbert ferry and the fall of Akzeriuth, the world map plays its own music again instead of the music
  of the last town.
- AI texture upscaling now also works above 60 fps.
- A save state made with a different disc image (for example USA and undub) is now refused with a message instead of
  loading with broken sound. Save states from 0.4.0 and older still load, with a warning.
- After Stop game, the launcher's Play page no longer stays on "In game".

## 0.4.0 - 2026-12-12

### Added
- The game can start without the launcher: on its first start it sets itself up from your disc image. This helps on
  Steam Deck and other SteamOS handhelds under Proton, and on Linux without WebKitGTK.
- Cheats: a Cheats page in the launcher (Windows and Linux) with a built-in list you can switch on and off, and
  your own PCSX2 .pnach files. Only codes that change the game's data work.

### Changed
- The game runs faster: it needs less CPU work for the same scenes.
- The music keeps its normal tempo when the game runs slowly.

### Fixed
- On Windows, the game now starts when the disc image is in a folder whose name has Japanese or other characters
  your system's language does not use.
- Loading a save state could make the music crackle in some scenes, such as the manor garden.

## 0.3.0 - 2026-12-09

### Added
- Texture packs: Settings > Textures and text imports a pack in PCSX2's format (a .zip or a folder), and the game
  shows its pictures in place of the originals. It works with the Native and PCSX2 renderers on Windows and with
  the Native renderer on Linux. HD packs cost GPU time. On the Native renderer a pack is shown at most at your
  chosen resolution.
- Works with the Quiver launcher; a copy installed through Quiver leaves updates to Quiver.
- The Native renderer keeps its own shader cache, so it no longer rebuilds its shaders after the graphics driver's
  cache is cleared.

### Changed
- The FPS display (F3) is now a small bar in the bottom-left corner that also shows frame time, memory use and,
  where available, GPU time and video memory.
- The Native renderer does less work per frame in battles, towns and on the world map.
- Sharp scaling uses less GPU time when the picture is stretched to the screen.

### Fixed
- The picture on the Native renderer is no longer slightly blurred vertically.
- On graphics cards that cannot run the Native renderer well (many AMD Radeon cards), the game now starts with
  another renderer instead of running very slowly.

## 0.2.0 - 2026-12-03

### Added
- Linux (experimental): the game and the launcher for 64-bit Linux in one archive. It needs glibc 2.35 or newer
  (Ubuntu 22.04, Debian 12, Fedora 36 or later) and Vulkan drivers. So far it has been tested only in software
  rendering, not yet on Linux graphics cards or with sound. See PLAYING.md for the packages it needs.
- macOS (Apple Silicon, macOS 14.4 or later): a native build of the game and the launcher (Tales of the Abyss.app)
  in one zip, with MoltenVK and SDL3. The launcher extracts the game's files from your disc image itself.
  Not on macOS: AI texture upscaling, the PCSX2 renderer and the built-in updater.
- HD button icons: above 1x resolution the button prompts are drawn sharp at the game's resolution, in the
  PlayStation, Xbox or keyboard style you chose. On by default; `NativeHdIcons=0` under `[Display]` in toa.ini
  turns them off.
- Texture upscaling (Settings > Upscaling, off by default): xBRZ, Hybrid, or AI on Windows. AI textures are
  prepared ahead and kept on disk; you choose how much space they may take (1 to 64 GB).
- Sharp text (Settings > Upscaling, off by default): letters and menu art stay clean instead of blurry at a raised
  resolution.
- Updates on Windows: from this version on, the launcher checks for a new release when it opens (Tools > Updates)
  and can install it in place. Your settings and saves stay as they are. Coming from 0.1.0, move to this version
  by hand once (PLAYING.md, "Updating from 0.1.0").
- First start also accepts an undubbed image made from the USA disc.

### Changed
- The launcher has a new look, with colours taken from the game icon, and uses big or maximized windows better:
  pages sit in the middle, Settings gets side tabs, and Play shows the disc and the log beside it.
- The chips under Play show the renderer, resolution, frame rate and the other main settings at a glance.
- Settings no longer jumps when you pick an option, and "Saved" shows on the toa.ini line.

### Fixed
- Button icons in help bars are no longer cut off on the left.
- With AI textures, item pictures in the camp menu show their upscaled version right away.

## 0.1.0 - 2026-11-29

Initial release.
