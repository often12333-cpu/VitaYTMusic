# YT Music Vita (standalone, unofficial)

Homebrew client for a modded PS Vita / PSTV (HENkaku or Ensō, firmware up to 3.74).
No PC or companion server: the Vita does TLS, search, stream decoding and playback itself.

## Build
* GitHub: push this folder, run Actions > "Build VPK", download `YTMusicVita-vpk`.
* Local: install VitaSDK + packages (vdpm): vita2d, curl, mbedtls, opus, freetype, libpng, libjpeg-turbo, zlib.
  Then `cmake -S . -B build && cmake --build build` -> `build/YTMusicVita.vpk`.

## Install
Copy the VPK to the Vita (VitaShell FTP/USB), open it in VitaShell, press X. Set the Vita clock correctly (TLS checks certificate dates).

## Controls
D-pad up/down move, left/right volume | X play / open playlist | O pause | L/R prev/next
Triangle search | Square library (needs sign-in) | Start sign in/out | Select stop

## Google sign-in (optional)
Uses OAuth device flow with YOUR OWN credentials:
1. console.cloud.google.com > new project > enable "YouTube Data API v3".
2. OAuth consent screen: External, add your Google account as a Test user.
3. Credentials > Create OAuth client ID > type **TVs and Limited Input devices**.
4. Put the id/secret in `ux0:data/YTMVita/config.txt` (created on first launch):
   client_id=...   client_secret=...
5. Press Start in the app, open the shown URL on your phone, enter the code.
Gives access to Liked videos + your playlists. Apps in "Testing" mode: Google expires the refresh token after ~7 days, so sign in again then.
The refresh token is stored unencrypted in `ux0:data/YTMVita/token.txt`.

## If playback stops working
YouTube changes its internal API often. Override in config.txt:
`player_client_id`, `player_client_version`, `player_user_agent`, `player_client_json`, `web_client_version`.
The bundled `cacert.pem` is a snapshot of Mozilla's roots; replace it (rebuild) if TLS errors appear years from now.

## Known limits
Audio only (Opus/WebM itag 251, 250 or 249), no Premium/ad-free, no YTM-specific library (YouTube playlists only),
first 50 playlist entries, no seeking, plain-text token storage. Unofficial: uses YouTube's private endpoints, which may
conflict with YouTube's Terms of Service. Personal use only.
