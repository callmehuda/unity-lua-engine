-- ---------------------------------------------------------------------------
-- webui/init.lua - a clean local WebUI settings/console starter.
--
-- Serves http://<phone-ip>:8080/ from inside the game process:
--   * settings persisted to settings.json next to the scripts (json + fs)
--   * a live console tail backed by log.history()
--   * an accept/pause toggle round-tripped through the browser
--
-- The HTTP loop is a java.nio server (webui/server.lua) driven per frame by
-- Lua.on_update; while no frame driver exists it falls back to a 100ms
-- timer chain. on_unload closes the sockets before a hot reload.
--
-- Deploy: push examples/*.lua AND the examples/webui/ directory next to
-- your init.lua, then open http://<phone>:8080/ on the same Wi-Fi.
-- ---------------------------------------------------------------------------
local Server = require("webui.server")

local PORT = 8080
local settingsPath = Lua.scripts_dir() .. "/settings.json"

-- ---- settings (json + fs) --------------------------------------------------
local function loadSettings()
    local ok, text = pcall(function()
        return fs.read(settingsPath)
    end)
    if ok and text then
        local v, err = json.decode(text)
        if v then return v end
    end
    return { accept = true, greeting = "hello from UnityLua" }
end

local function saveSettings(s)
    pcall(function() fs.write(settingsPath, json.encode(s)) end)
end

-- ---- the page (kept minimal on purpose) ------------------------------------
local function page(s)
    return [[<!doctype html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>UnityLua WebUI</title>
<style>
 body{font-family:system-ui;margin:2rem;background:#111;color:#eee}
 .card{background:#1c1c1c;border:1px solid #333;border-radius:8px;
       padding:1rem 1.25rem;margin-bottom:1rem;max-width:40rem}
 h1{font-size:1.1rem;margin:0 0 .75rem}
 button{background:#2a6;border:0;color:#042;font-weight:600;
        padding:.45rem 1rem;border-radius:6px;cursor:pointer}
 button.off{background:#666;color:#eee}
 pre{white-space:pre-wrap;font-size:.8rem;max-height:14rem;overflow:auto;
     background:#111;border-radius:6px;padding:.6rem;margin:0}
 .row{display:flex;gap:.75rem;align-items:center;margin:.4rem 0}
 .muted{color:#888}
</style></head><body>
<div class="card"><h1>UnityLua settings</h1>
 <div class="row"><input id="greeting" value="]] .. tostring(s.greeting) .. [[">
  <button onclick="save()">save</button></div>
 <div class="row"><button id="toggle" onclick="toggle()">accepting: ]] ..
 tostring(s.accept) .. [[</button>
  <span class="muted">pause/resume the server loop</span></div>
</div>
<div class="card"><h1>console</h1><pre id="log">loading…</pre></div>
<script>
async function api(path, opts){ return (await fetch(path, opts)).json() }
async function refresh(){
  const s = await api('/api/state');
  document.getElementById('toggle').textContent =
    'accepting: ' + s.accept;
  document.getElementById('toggle').className = s.accept?'':'off';
  const l = await api('/api/logs');
  document.getElementById('log').textContent = l.lines.join('\n') || '(empty)';
}
async function save(){
  const g = {greeting: document.getElementById('greeting').value};
  await api('/api/set', {method:'POST',
    headers:{'Content-Type':'application/json'},
    body: JSON.stringify(g)});
  refresh();
}
async function toggle(){
  await api('/api/set', {method:'POST',
    headers:{'Content-Type':'application/json'},
    body: JSON.stringify({accept: 'flip'})});
  refresh();
}
setInterval(refresh, 2000); refresh();
</script></body></html>]]
end

-- ---- module body ------------------------------------------------------------
local function start()
    local settings = loadSettings()
    local server = Server.open(PORT)
    log.i("webui: listening on http://0.0.0.0:%d (open it from your browser)",
          PORT)

    local stats = { requests = 0 }

    local function on_request(text)
        stats.requests = stats.requests + 1
        local method, path = text:match("^(%u+)%s+(%S+)")
        if not method then return nil end

        if method == "GET" and path == "/" then
            return 200, "text/html; charset=utf-8", page(settings)
        end
        if method == "GET" and path == "/api/state" then
            return 200, "application/json", json.encode({
                accept = settings.accept,
                greeting = settings.greeting,
                port = PORT,
                requests = stats.requests,
                version = Lua.version,
            })
        end
        if method == "GET" and path == "/api/logs" then
            return 200, "application/json",
                   json.encode({ lines = log.history(50) })
        end
        if method == "POST" and path == "/api/set" then
            local body = text:match("\r\n\r\n(.*)$")
            local v, err = json.decode(body or "")
            if not v then
                return 400, "application/json",
                       json.encode({ error = tostring(err) })
            end
            if v.accept == "flip" then settings.accept = not settings.accept
            elseif v.accept ~= nil then settings.accept = v.accept end
            if v.greeting then settings.greeting = tostring(v.greeting) end
            saveSettings(settings)
            log.i("webui: settings updated (accept=%s greeting=%q)",
                  tostring(settings.accept), settings.greeting)
            return 200, "application/json", json.encode({ ok = true })
        end
        return 404, "application/json", json.encode({ error = "no route" })
    end

    -- drive the loop per frame; fall back to a timer chain without a driver
    local stopTick
    local okUp = pcall(Lua.on_update, function()
        if settings.accept then server:tick(on_request) end
    end)
    if not okUp then
        log.w("webui: no frame driver; using the 100ms fallback tick")
        local function chain()
            if settings.accept then server:tick(on_request) end
            Lua.after(0.1, chain)
        end
        Lua.after(0.1, chain)
    end

    Lua.on_unload(function()
        server:close()
        log.i("webui: sockets closed by on_unload (%d request(s) served)",
              stats.requests)
    end)

end

local ok, err = pcall(start)
if not ok then
    log.e("webui: failed to start: %s", tostring(err))
end

