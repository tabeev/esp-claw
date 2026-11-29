local capability = require("capability")
local json = require("json")
local storage = require("storage")

local a = type(args) == "table" and args or {}
local name = a.name
assert(type(name) == "string" and #name > 0 and #name <= 100,
       "name must be a non-empty station name of at most 100 bytes")

local function encode(value)
    return (value:gsub("([^A-Za-z0-9_%.~%-])", function(char)
        return string.format("%%%02X", string.byte(char))
    end))
end

local endpoint = "https://de1.api.radio-browser.info/json/stations/search?name=" ..
    encode(name) .. "&hidebroken=true&order=clickcount&reverse=true&limit=10"
local ok, response, err = capability.call("http_request", {
    url = endpoint,
    method = "GET",
    timeout_ms = 15000,
    max_body_bytes = 32768,
})
assert(ok, err or response or "Radio Browser request failed")
local status, body = response:match("^HTTP (%d+)\n(.*)$")
assert(status == "200" and body, "Radio Browser returned " .. tostring(response))
local stations = json.decode(body)
assert(type(stations) == "table", "Radio Browser returned invalid JSON")

local selected
for _, station in ipairs(stations) do
    local url = station.url_resolved
    local codec = type(station.codec) == "string" and station.codec:upper() or ""
    local bitrate = tonumber(station.bitrate) or 0
    if (codec == "MP3" or codec == "AAC") and
       bitrate > 0 and bitrate <= 192 and
       type(url) == "string" and
       (url:match("^https?://")) and
       not url:match("%.m3u8?[%?]?") and
       not url:match("%.pls[%?]?") then
        selected = station
        break
    end
end
assert(selected, "No direct MP3 or AAC stream found for " .. name)

local directory = storage.join_path(storage.get_root_dir(), "radio")
if not storage.exists(directory) then
    assert(storage.mkdir(directory))
end
local path = storage.join_path(directory, "station.url")
assert(storage.write_file(path, selected.url_resolved .. "\n"))
print("Selected radio station: " .. tostring(selected.name) ..
      " (" .. tostring(selected.codec) .. ")")
print("Stream: " .. selected.url_resolved)
