-- ctp.lua — Wireshark dissector for Custom Ticket Protocol (CTP) v2
-- 安裝：放到 Wireshark「個人 Lua 外掛」資料夾，重新載入（Ctrl+Shift+L）
-- 預設埠 9000；其他埠可在封包上「Decode As... → CTP」
-- 回應本身不帶請求類型，所以依（TCP stream, Request ID）記住請求的 OpCode，
-- 再照 docs/protocol.md 第 3 節展開結果欄位。

local ctp = Proto("CTP", "Custom Ticket Protocol")

local opcodes = {
    [0x01] = "LOGIN", [0x02] = "QUERY", [0x03] = "BOOK", [0x04] = "CANCEL",
    [0x05] = "ORDER", [0x06] = "HEARTBEAT", [0x07] = "LOGOUT", [0x08] = "TRAINS",
    [0x80] = "RESPONSE", [0xFF] = "ERROR",
}
local statuses = {
    [0] = "OK", [1] = "SOLD_OUT", [2] = "ALREADY_BOOKED", [3] = "NOT_OWNER",
    [4] = "AUTH_REQUIRED", [5] = "AUTH_FAIL", [6] = "BAD_CRC", [7] = "TOO_LARGE",
    [8] = "BUSY", [9] = "BAD_MAGIC", [10] = "BAD_VERSION", [11] = "BAD_REQUEST",
    [12] = "NOT_FOUND", [13] = "INTERNAL", [14] = "INVALID_ROUTE", [15] = "NOT_SUPPORTED",
}
local stations = {
    [1] = "Taipei", [2] = "Taoyuan", [3] = "Hsinchu", [4] = "Taichung",
    [5] = "Chiayi", [6] = "Tainan", [7] = "Kaohsiung",
}
local classes = { [0] = "any", [1] = "standard", [2] = "business" }
local prefs = { [0] = "none", [1] = "window", [2] = "aisle" }
local states = { [1] = "ACTIVE", [2] = "CANCELLED" }

local f = ctp.fields
f.magic    = ProtoField.uint16("ctp.magic", "Magic", base.HEX)
f.version  = ProtoField.uint8("ctp.version", "Version")
f.opcode   = ProtoField.uint8("ctp.opcode", "OpCode", base.HEX, opcodes)
f.length   = ProtoField.uint32("ctp.length", "Length")
f.reqid    = ProtoField.uint32("ctp.request_id", "Request ID")
f.crc      = ProtoField.uint32("ctp.crc32", "CRC32", base.HEX)
f.status   = ProtoField.uint16("ctp.status", "Status", base.DEC, statuses)
f.user     = ProtoField.string("ctp.user", "Username")
f.date     = ProtoField.uint32("ctp.date", "Date (YYYYMMDD, 0 = default/all)")
f.train    = ProtoField.uint32("ctp.train_id", "Train")
f.from     = ProtoField.uint8("ctp.from", "From", base.DEC, stations)
f.to       = ProtoField.uint8("ctp.to", "To", base.DEC, stations)
f.class    = ProtoField.uint8("ctp.class", "Class", base.DEC, classes)
f.pref     = ProtoField.uint8("ctp.seat_pref", "Seat preference", base.DEC, prefs)
f.qty      = ProtoField.uint8("ctp.qty", "Quantity")
f.reserved = ProtoField.bytes("ctp.reserved", "Reserved")
f.order    = ProtoField.uint32("ctp.order_id", "Order ID")
f.userid   = ProtoField.uint32("ctp.user_id", "User ID")
f.remain   = ProtoField.uint32("ctp.remaining", "Remaining")
f.total    = ProtoField.uint32("ctp.total", "Total")
f.count    = ProtoField.uint16("ctp.count", "Count")
f.count8   = ProtoField.uint8("ctp.seat_count", "Seat count")
f.first    = ProtoField.uint32("ctp.first_date", "First date")
f.last     = ProtoField.uint32("ctp.last_date", "Last date")
f.depart   = ProtoField.uint16("ctp.depart", "Depart (minutes after midnight)")
f.arrive   = ProtoField.uint16("ctp.arrive", "Arrive (minutes after midnight)")
f.leftstd  = ProtoField.uint32("ctp.left_standard", "Seats left, standard")
f.leftbus  = ProtoField.uint32("ctp.left_business", "Seats left, business")
f.state    = ProtoField.uint8("ctp.state", "State", base.DEC, states)
f.car      = ProtoField.uint8("ctp.car", "Car")
f.row      = ProtoField.uint8("ctp.row", "Row")
f.seat     = ProtoField.string("ctp.seat", "Seat")
f.body     = ProtoField.bytes("ctp.body", "Body")

local tcp_stream = Field.new("tcp.stream")
local req_ops = {}   -- "stream:reqid" → 請求的 OpCode

local HDR = 16

local function hhmm(m)
    local s = string.format("%02d:%02d", math.floor(m / 60) % 24, m % 60)
    return m >= 1440 and s .. "+1" or s
end

local function add_seat(t, tvb, o)
    local s = t:add(tvb(o, 4), string.format("Seat: car %d row %d %s, %s",
        tvb(o, 1):uint(), tvb(o + 1, 1):uint(), tvb(o + 2, 1):string(),
        classes[tvb(o + 3, 1):uint()] or "?"))
    s:add(f.car, tvb(o, 1)); s:add(f.row, tvb(o + 1, 1))
    s:add(f.seat, tvb(o + 2, 1)); s:add(f.class, tvb(o + 3, 1))
end

local function request_body(t, tvb, op, b, len)
    if op == 0x01 and len >= 2 then
        local ul = tvb(b, 1):uint()
        t:add(f.user, tvb(b + 1, ul))
        t:add(tvb(b + 1 + ul, len - 1 - ul), "Password: (hidden)")
    elseif op == 0x08 and len == 8 then
        t:add(f.date, tvb(b, 4)); t:add(f.from, tvb(b + 4, 1)); t:add(f.to, tvb(b + 5, 1))
        t:add(f.reserved, tvb(b + 6, 2))
    elseif (op == 0x02 and len == 12) or (op == 0x03 and len == 16) then
        t:add(f.date, tvb(b, 4)); t:add(f.train, tvb(b + 4, 4))
        t:add(f.from, tvb(b + 8, 1)); t:add(f.to, tvb(b + 9, 1)); t:add(f.class, tvb(b + 10, 1))
        if op == 0x02 then
            t:add(f.reserved, tvb(b + 11, 1))
        else
            t:add(f.pref, tvb(b + 11, 1)); t:add(f.qty, tvb(b + 12, 1))
            t:add(f.reserved, tvb(b + 13, 3))
        end
    elseif op == 0x04 and len == 4 then
        t:add(f.order, tvb(b, 4))
    elseif op == 0x05 and len == 4 then
        t:add(f.date, tvb(b, 4))
    elseif len > 0 then
        t:add(f.body, tvb(b, len))
    end
end

-- b 指向 status 之後，len 是 status 之後的長度
local function response_body(t, tvb, req_op, st, b, len)
    if len == 0 then return end
    if req_op == 0x01 and st == 0 and len == 4 then
        t:add(f.userid, tvb(b, 4))
    elseif req_op == 0x08 and st == 0 and len >= 14 then
        local n = tvb(b, 2):uint()
        t:add(f.count, tvb(b, 2)); t:add(f.date, tvb(b + 2, 4))
        t:add(f.first, tvb(b + 6, 4)); t:add(f.last, tvb(b + 10, 4))
        for i = 0, n - 1 do
            local o = b + 14 + 16 * i
            if o + 16 > b + len then break end
            local e = t:add(tvb(o, 16), string.format("Train %d  %s → %s  standard %d, business %d",
                tvb(o, 4):uint(), hhmm(tvb(o + 4, 2):uint()), hhmm(tvb(o + 6, 2):uint()),
                tvb(o + 8, 4):uint(), tvb(o + 12, 4):uint()))
            e:add(f.train, tvb(o, 4)); e:add(f.depart, tvb(o + 4, 2)); e:add(f.arrive, tvb(o + 6, 2))
            e:add(f.leftstd, tvb(o + 8, 4)); e:add(f.leftbus, tvb(o + 12, 4))
        end
    elseif req_op == 0x02 and st == 0 and len == 12 then
        t:add(f.train, tvb(b, 4)); t:add(f.remain, tvb(b + 4, 4)); t:add(f.total, tvb(b + 8, 4))
    elseif req_op == 0x03 and st == 0 and len >= 8 then
        t:add(f.remain, tvb(b, 4)); t:add(f.count8, tvb(b + 4, 1)); t:add(f.reserved, tvb(b + 5, 3))
        for i = 0, tvb(b + 4, 1):uint() - 1 do
            local o = b + 8 + 8 * i
            if o + 8 > b + len then break end
            local e = t:add(tvb(o, 8), "Booked seat")
            e:add(f.order, tvb(o, 4)); add_seat(e, tvb, o + 4)
        end
    elseif req_op == 0x03 and len == 4 then
        t:add(f.remain, tvb(b, 4))                    -- SOLD_OUT
    elseif req_op == 0x04 and st == 0 and len == 8 then
        t:add(f.order, tvb(b, 4)); t:add(f.remain, tvb(b + 4, 4))
    elseif req_op == 0x05 and st == 0 and len >= 4 then
        local n = tvb(b, 2):uint()
        t:add(f.count, tvb(b, 2)); t:add(f.reserved, tvb(b + 2, 2))
        for i = 0, n - 1 do
            local o = b + 4 + 20 * i
            if o + 20 > b + len then break end
            local e = t:add(tvb(o, 20), string.format("Order %d  train %d  %s → %s  %s",
                tvb(o, 4):uint(), tvb(o + 8, 4):uint(), stations[tvb(o + 12, 1):uint()] or "?",
                stations[tvb(o + 13, 1):uint()] or "?", states[tvb(o + 14, 1):uint()] or "?"))
            e:add(f.order, tvb(o, 4)); e:add(f.date, tvb(o + 4, 4)); e:add(f.train, tvb(o + 8, 4))
            e:add(f.from, tvb(o + 12, 1)); e:add(f.to, tvb(o + 13, 1)); e:add(f.state, tvb(o + 14, 1))
            e:add(f.reserved, tvb(o + 15, 1)); add_seat(e, tvb, o + 16)
        end
    else
        t:add(f.body, tvb(b, len))
    end
end

local function dissect_one(tvb, pinfo, tree, off)
    local op = tvb(off + 3, 1):uint()
    local len = tvb(off + 4, 4):uint()
    local reqid = tvb(off + 8, 4):uint()
    local key = tostring(tcp_stream() and tcp_stream().value or 0) .. ":" .. reqid
    local name = opcodes[op] or "?"
    local t = tree:add(ctp, tvb(off, HDR + len), string.format("CTP %s req=%d", name, reqid))
    t:add(f.magic, tvb(off, 2))
    t:add(f.version, tvb(off + 2, 1))
    t:add(f.opcode, tvb(off + 3, 1))
    t:add(f.length, tvb(off + 4, 4))
    t:add(f.reqid, tvb(off + 8, 4))
    t:add(f.crc, tvb(off + 12, 4))
    local b = off + HDR
    if op == 0x80 or op == 0xFF then
        if len >= 2 then
            local st = tvb(b, 2):uint()
            t:add(f.status, tvb(b, 2))
            local req_op = req_ops[key]
            if req_op then
                t:append_text(string.format(" (%s %s)", opcodes[req_op] or "?", statuses[st] or st))
                name = string.format("%s %s", opcodes[req_op] or "?", statuses[st] or st)
            end
            response_body(t, tvb, op == 0x80 and req_op or nil, st, b + 2, len - 2)
        end
    else
        if not pinfo.visited then req_ops[key] = op end
        request_body(t, tvb, op, b, len)
    end
    return name
end

function ctp.dissector(tvb, pinfo, tree)
    local off, names = 0, {}
    while off < tvb:len() do
        local remain = tvb:len() - off
        if remain < HDR then
            pinfo.desegment_offset = off
            pinfo.desegment_len = HDR - remain
            return
        end
        local len = tvb(off + 4, 4):uint()
        if tvb(off, 2):uint() ~= 0x4354 or len > 4096 then
            break  -- 非 CTP 或分框失準，不再解析
        end
        if remain < HDR + len then
            pinfo.desegment_offset = off
            pinfo.desegment_len = HDR + len - remain
            return
        end
        names[#names + 1] = dissect_one(tvb, pinfo, tree, off)
        off = off + HDR + len
    end
    pinfo.cols.protocol = "CTP"
    pinfo.cols.info = table.concat(names, ", ")
end

DissectorTable.get("tcp.port"):add(9000, ctp)
