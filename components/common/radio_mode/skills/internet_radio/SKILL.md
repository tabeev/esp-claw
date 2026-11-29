---
{
  "name": "internet_radio",
  "description": "Find an internet radio station by name and set what the device plays when its radio button is pressed.",
  "metadata": {
    "cap_groups": ["cap_lua"]
  }
}
---

# Internet Radio

The device's radio button starts or stops the selected live audio stream. It
uses `DATA/radio/station.url` if present, otherwise the board's bundled default.
The device needs Wi-Fi and an audio output device.

When the user asks to change the radio station, run
`{CUR_SKILL_DIR}/scripts/select_station.lua` with `lua_run_script` and an
`args` object containing the station `name`. The script searches the same Radio
Browser directory used by radio-browser-mcp, filters for a direct MP3 or AAC
stream, and saves its resolved URL under the writable DATA root. Report the
station name and stream selected. If no suitable stream is found, report the
error and leave the previous selection intact.

Example arguments: `{"name":"SomaFM Groove Salad"}`.

The script calls `http_request` for `de1.api.radio-browser.info`. That host
must be allowed in the device's HTTP request allowlist.
