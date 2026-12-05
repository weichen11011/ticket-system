-- ctp.lua — Wireshark dissector for Custom Ticket Protocol (CTP) v1
-- 安裝：放到 Wireshark「個人 Lua 外掛」資料夾，重新載入（Ctrl+Shift+L）
-- 預設埠 9000；其他埠可在封包上「Decode As... → CTP」

local ctp = Proto("CTP", "Custom Ticket Protocol")

local opcodes = {
    [0x01] = "LOGIN", [0x02] = "QUERY", [0x03] = "BOOK", [0x04] = "CANCEL",
    [0x05] = "ORDER", [0x06] = "HEARTBEAT", [0x07] = "LOGOUT",
    [0x80] = "RESPONSE", [0xFF] = "ERROR",
}
local statuses = {
    [0] = "OK", [1] = "SOLD_OUT", [2] = "ALREADY_BOOKED", [3] = "NOT_OWNER",
    [4] = "AUTH_REQUIRED", [5] = "AUTH_FAIL", [6] = "BAD_CRC", [7] = "TOO_LARGE",
    [8] = "BUSY", [9] = "BAD_MAGIC", [10] = "BAD_VERSION", [11] = "BAD_REQUEST",
    [12] = "NOT_FOUND", [13] = "INTERNAL",
}

local f = ctp.fields
f.magic   = ProtoField.uint16("ctp.magic", "Magic", base.HEX)
f.version = ProtoField.uint8("ctp.version", "Version")
f.opcode  = ProtoField.uint8("ctp.opcode", "OpCode", base.HEX, opcodes)
f.length  = ProtoField.uint32("ctp.length", "Length")
f.reqid   = ProtoField.uint32("ctp.request_id", "Request ID")
f.crc     = ProtoField.uint32("ctp.crc32", "CRC32", base.HEX)
f.status  = ProtoField.uint16("ctp.status", "Status", base.DEC, statuses)
f.u32     = ProtoField.uint32("ctp.value", "Value")
f.user    = ProtoField.string("ctp.user", "Username")
f.body    = ProtoField.bytes("ctp.body", "Body")

local HDR = 16

local function dissect_one(tvb, pinfo, tree, off)
    local op = tvb(off + 3, 1):uint()
    local len = tvb(off + 4, 4):uint()
    local t = tree:add(ctp, tvb(off, HDR + len),
        string.format("CTP %s req=%d", opcodes[op] or "?", tvb(off + 8, 4):uint()))
    t:add(f.magic, tvb(off, 2))
    t:add(f.version, tvb(off + 2, 1))
    t:add(f.opcode, tvb(off + 3, 1))
    t:add(f.length, tvb(off + 4, 4))
    t:add(f.reqid, tvb(off + 8, 4))
    t:add(f.crc, tvb(off + 12, 4))
    local b = off + HDR
    if len > 0 then
        if op == 0x80 or op == 0xFF then
            t:add(f.status, tvb(b, 2))
            local i = 2
            while i + 4 <= len do
                t:add(f.u32, tvb(b + i, 4)); i = i + 4
            end
        elseif op == 0x01 then
            local ul = tvb(b, 1):uint()
            t:add(f.user, tvb(b + 1, ul))
            t:add(tvb(b + 1 + ul, len - 1 - ul), "Password: (hidden)")
        elseif len == 4 then
            t:add(f.u32, tvb(b, 4))
        else
            t:add(f.body, tvb(b, len))
        end
    end
    return opcodes[op] or "?"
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
