-- ---------------------------------------------------------------------------
-- webui/server.lua - a tiny non-blocking HTTP server on java.nio, driven by
-- the caller's tick (on_update). Every Java object below is reached through
-- the dynamic `jni` module - no bundled OpenSSL/libcurl, no Java-side code.
--
-- Limitations by design (starter example): no HTTPS, single-write responses
-- (fine for small payloads on loopback/LAN), one request per connection.
-- ---------------------------------------------------------------------------
local Server = {}

local Selector = jni.class("java.nio.channels.Selector")
local SSC = jni.class("java.nio.channels.ServerSocketChannel")
local SelectionKey = jni.class("java.nio.channels.SelectionKey")
local ByteBuffer = jni.class("java.nio.ByteBuffer")
local InetSocketAddress = jni.class("java.net.InetSocketAddress")
local StandardCharsets = jni.class("java.nio.charset.StandardCharsets")
local JString = jni.class("java.lang.String")

-- SelectionKey constants (reflection: public static int fields)
local OP_ACCEPT = SelectionKey:get_static("OP_ACCEPT")   -- 16
local OP_READ = SelectionKey:get_static("OP_READ")       -- 1

local utf8 = StandardCharsets:get_static("UTF_8")

-- byte[] (JavaObject) -> Lua string; count bytes
local function jbytesToString(bytes, len)
    -- String(byte[], int offset, int length, Charset)
    local s = JString:new(bytes, 0, len, utf8)
    return s:to_string()
end

local function stringToJBytes(text)
    local s = JString:new(text)
    return s:call("getBytes", utf8)   -- byte[] (JavaObject)
end

function Server.open(port)
    local self = setmetatable({}, { __index = Server })
    self.selector = Selector:open()
    self.channel = SSC:open()
    self.channel:call("configureBlocking", false)
    self.channel:call("bind", InetSocketAddress:new(port))
    self.channel:call("register", self.selector, OP_ACCEPT)
    self.port = port
    return self
end

-- One tick: accept new connections, read whatever arrived, dispatch to
-- on_request(requestText) -> status, contentType, body | nil.
function Server:tick(on_request)
    local n = self.selector:call("selectNow")
    if not n or n == 0 then return end
    local keys = self.selector:call("selectedKeys")
    local it = keys:call("iterator")
    while it:call("hasNext") do
        local key = it:call("next")
        keys:call("remove")                    -- Set.remove(key)
        if key:call("isValid") then
            local ops = key:call("readyOps")   -- int
            if ops and (ops % 32) == OP_ACCEPT then
                -- ready to accept: bit 4 (value 16)
                local server = key:call("channel")
                local client = server:call("accept")
                if client ~= nil and client:is_null() == false then
                    client:call("configureBlocking", false)
                    client:call("register", self.selector, OP_READ)
                end
            elseif ops and (ops % 2) == OP_READ then
                -- readable: bit 0 (value 1)
                local ch = key:call("channel")
                local buf = ByteBuffer:call_static("allocate", 4096)
                local got = ch:call("read", buf)
                if got and got > 0 then
                    buf:call("flip")
                    local bytes = buf:call("array")
                    local text = jbytesToString(bytes, got)
                    local status, ctype, body = on_request(text)
                    if status then
                        self:respond(ch, status, ctype, body)
                    end
                else
                    pcall(function() ch:call("close") end)  -- peer closed
                end
            end
        end
    end
end

function Server:respond(ch, status, contentType, body)
    body = body or ""
    local head = string.format(
        "HTTP/1.1 %d OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n" ..
        "Connection: close\r\nCache-Control: no-store\r\n\r\n",
        status, contentType, #body)
    local payload = head .. body
    -- wrap(byte[]) is static; the channel write drains it in one go for
    -- small pages
    local buf = ByteBuffer:call_static("wrap", stringToJBytes(payload))
    pcall(function() ch:call("write", buf) end)
    pcall(function() ch:call("close") end)
end

function Server:close()
    pcall(function() self.channel:call("close") end)
    pcall(function() self.selector:call("close") end)
end

return Server
