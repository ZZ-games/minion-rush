# Minion Rush browser port (private experiment)

AndroidRecomp build of Minion Rush v10.5.0c (Android ARM64 → C → WebAssembly). Personal interoperability
experiment; it contains Gameloft/Illumination code and data and is not for distribution.

**State:** the engine boots, renders through WebGL2 with 0 GL errors and draws its first splash/UI textures; it
does not reach a menu or gameplay yet (see PORT-STATUS.md in the source folder).

## Run
Any static host works (GitHub Pages included): open `index.html`. The first visit installs `coi-sw.js` and
reloads once, which enables SharedArrayBuffer (needed for the game's threads). Use Chrome/Edge, keep the tab visible.

Locally: `python -m http.server 8000` in this folder, then http://localhost:8000/.

## Files
`index.*` build output · `coi-sw.js` cross-origin-isolation service worker · `assets/` the APK's assets, fetched
on demand · `assets/__index.json` file listing (replaces the dev server's `/__ls`). Rebuilt by
`work/make_site.py` from the source folder.
