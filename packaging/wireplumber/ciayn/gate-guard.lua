-- CiAYN gate guard for WirePlumber 0.5.19
--
-- Keeps playback streams from being linked anywhere while CiAYN's routing is
-- armed and its gate (the lingering "ciayn-audio-sink" smart-filter sink) is
-- not yet registered as a smart filter. Without it, WirePlumber links
-- existing streams straight to the output for a few milliseconds after every
-- start, before filter-utils has scanned the filters
-- (linking/linkable-added-immediate pushes select-target with an empty
-- filter list), which lets unprocessed audio through.
--
-- While CiAYN is enabled a playback stream may be linked only to the gate.
-- Three select-target hooks, so that no single ordering assumption carries
-- the guarantee:
--   hold     before linking/find-defined-target: gate not registered ->
--            stop the event (nothing is searched, nothing linked)
--   confine  after linking/get-filter-from-target, before linking/prepare-link:
--            gate registered, not bypassed, resolved target is any sink other
--            than the gate (an explicit or moved target: a device, a virtual
--            sink, AirPlay) -> remove the stream's existing link, if any, and
--            stop the event: the stream is held silent; its requested target
--            is never replaced. Before prepare-link, because prepare-link
--            keeps a link that already points at the target.
--   veto     after linking/prepare-link, before linking/link-target: either
--            condition above -> clear the target (link-target: "nothing to
--            link to"). Second layer.
-- They only ever block or unlink; they never route. Explicit bypass of the
-- gate (filter.smart.disabled) and disarm pass everything through.
--
-- Armed iff WirePlumber was started with CIAYN_GATE_GUARD=1 (set only by
-- CiAYN's wireplumber.service drop-in, together with the ciayn-guarded
-- profile) and CiAYN has not disarmed it. Without the start token the script
-- registers nothing at all. While armed, a missing gate means every playback
-- stream stays unlinked (fail closed).
--
-- Status and control: the hook publishes a WirePlumber-owned metadata object
-- "ciayn-guard" (it lives exactly as long as this WirePlumber process):
--   active = "<CIAYN_GATE_GUARD_NONCE> <version>"   activation echo, written
--            after the hooks are registered; CiAYN verifies the nonce (fresh
--            per enable) and that the metadata's owner is the current
--            wireplumber.service main process
--   state  = "armed" | "disarmed"
-- CiAYN disarms by writing disarm = "1" (explicit disable): from then on the
-- hook passes everything through, without a WirePlumber restart.
--
-- Part of CiAYN Audio. Installed only by an explicit `ciayn-routing guard
-- install`; never replaces stock WirePlumber files.

local VERSION = "2"
local GROUP = "ciayn-audio"
local META = "ciayn-guard"

-- Layer switches (tests patch a copy of this file to prove each layer alone).
local ENABLE_HOLD = true
local ENABLE_VETO = true
local ENABLE_ECHO = true
local ENABLE_CONFINE = true
local CONFINE_IN_VETO = true

local log = Log.open_topic ("s-ciayn-guard")

if os.getenv ("CIAYN_GATE_GUARD") ~= "1" then
  log:info ("CiAYN gate guard loaded without its start token: inactive")
  return
end

-- Self-check: the WirePlumber internals this guard relies on.
local futils = require ("filter-utils")
local lutils = require ("linking-utils")
local cutils = require ("common-utils")
for _, fn in ipairs ({ "is_filter_smart", "is_filter_disabled", "is_rescan_pending", "get_filter_from_target" }) do
  if type (futils [fn]) ~= "function" then
    error ("CiAYN gate guard: unsupported WirePlumber (filter-utils." .. fn .. " missing)")
  end
end
if type (lutils.unwrap_select_target_event) ~= "function" or type (lutils.lookupLink) ~= "function"
    or type (lutils.clearPriorityMediaRoleLink) ~= "function" or type (futils.get_filter_target) ~= "function"
    or type (cutils.getDefaultNode) ~= "function" then
  error ("CiAYN gate guard: unsupported WirePlumber (linking-utils functions missing)")
end

local disarmed = false

local function armed ()
  return not disarmed
end

local function gate_registered (source)
  -- type = "pw": ciayn.gate is a node info property, not a registry
  -- (global) property, which only carries a fixed subset of keys.
  local gate = source:call ("get-object-manager", "node"):lookup {
    Constraint { "ciayn.gate", "=", "1", type = "pw" },
  }
  return gate ~= nil
      and futils.is_filter_smart ("input", GROUP)
      and not futils.is_rescan_pending ()
end

local function guarded (si, si_props)
  if si_props ["item.node.type"] ~= "stream"
      or si_props ["item.node.direction"] ~= "output"
      or si_props ["media.type"] ~= "Audio" then
    return false
  end
  local node = si:get_associated_proxy ("node")
  return node == nil or node.properties ["node.link-group"] ~= GROUP
end

local function bypassed ()
  return futils.is_filter_disabled ("input", GROUP)
end

local function is_gate (target)
  local node = target and target:get_associated_proxy ("node")
  return node ~= nil and node.properties ["ciayn.gate"] == "1"
end

local function blocked (event)
  local source, _, si, si_props, _, target = lutils:unwrap_select_target_event (event)
  if not guarded (si, si_props) or not armed () or gate_registered (source) then
    return false
  end
  return true, source, si, si_props, target
end

-- The device the gate's audio ends up on: the gate filter's own target, or,
-- for a targetless gate (CiAYN's), the current default sink.
local function gate_destination_id (si_props)
  local t = futils.get_filter_target ("input", GROUP)
  if t ~= nil then
    local n = t:get_associated_proxy ("node")
    return n and n ["bound-id"]
  end
  return cutils.getDefaultNode (si_props, "input")
end

-- Gate registered, not bypassed, and the resolved target is not the gate.
-- A target that is the gate's own destination device is resolved to the gate
-- (the stream still ends up on the device it asked for, processed); any other
-- target is confined (held).
local function confined (event)
  local source, _, si, si_props, si_flags, target = lutils:unwrap_select_target_event (event)
  if target == nil or not guarded (si, si_props) or not armed ()
      or not gate_registered (source) or bypassed () or is_gate (target) then
    return false, si
  end
  local tnode = target:get_associated_proxy ("node")
  local dest = gate_destination_id (si_props)
  if tnode ~= nil and dest ~= nil and tnode ["bound-id"] == dest then
    local gate = futils.get_filter_from_target ("input", si_props ["media.type"], nil)
    if is_gate (gate) then
      return false, si, si_props, si_flags, target, gate
    end
  end
  return true, si, si_props, si_flags, target
end

-- Held streams, reported in the status metadata (held = "id:target,...").
local held = {}
local publish_held  -- set once the status metadata exists

if ENABLE_HOLD then
  SimpleEventHook {
    name = "ciayn/gate-guard/hold",
    before = "linking/find-defined-target",
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "select-target" },
      },
    },
    execute = function (event)
      local stop, _, si, si_props = blocked (event)
      if stop then
        log:info (si, string.format ("hold: %s (%s): CiAYN gate not registered",
            tostring (si_props ["node.name"]), tostring (si_props ["node.id"])))
        event:stop_processing ()
      end
    end
  }:register ()
end

if ENABLE_CONFINE then
  SimpleEventHook {
    name = "ciayn/gate-guard/confine",
    after = "linking/get-filter-from-target",
    before = "linking/prepare-link",
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "select-target" },
      },
    },
    execute = function (event)
      local stop, si, si_props, si_flags, target, gate = confined (event)
      if gate ~= nil then
        log:info (si, string.format ("confine: %s (%s) -> %s is the gate's destination: through the gate",
            tostring (si_props ["node.name"]), tostring (si_props ["node.id"]),
            tostring (target.properties ["node.name"])))
        si_flags.can_passthrough = false
        event:set_data ("target", gate)
      end
      if not stop then
        if si ~= nil and held [si.id] ~= nil then
          held [si.id] = nil
          if publish_held then publish_held () end
        end
        return
      end
      local tname = tostring (target.properties ["node.name"])
      if si_flags.peer_id then
        local link = lutils.lookupLink (si.id, si_flags.peer_id)
        if link ~= nil then
          if link.properties:get_boolean ("is.role.policy.link") then
            lutils.clearPriorityMediaRoleLink (link)
          end
          link:remove ()
        end
        si_flags.peer_id = nil
      end
      log:info (si, string.format ("confine: %s (%s) -> %s: held (CiAYN enabled)",
          tostring (si_props ["node.name"]), tostring (si_props ["node.id"]), tname))
      held [si.id] = tostring (si_props ["node.name"]) .. "(" .. tostring (si_props ["node.id"]) .. ")->" .. tname
      if publish_held then publish_held () end
      event:stop_processing ()
    end
  }:register ()
end

if ENABLE_VETO then
  SimpleEventHook {
    name = "ciayn/gate-guard/veto",
    after = "linking/prepare-link",
    before = "linking/link-target",
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "select-target" },
      },
    },
    execute = function (event)
      local stop, _, si, si_props, target = blocked (event)
      local reason = "CiAYN gate not registered"
      if not stop and CONFINE_IN_VETO then
        stop, si, si_props, _, target = confined (event)
        reason = "target is not the CiAYN gate"
      end
      if stop and target ~= nil then
        log:info (si, string.format ("veto: %s (%s) -> %s: " .. reason,
            tostring (si_props ["node.name"]), tostring (si_props ["node.id"]),
            tostring (target.properties ["node.name"])))
        event:set_data ("target", nil)
      end
    end
  }:register ()
end

-- Status / control metadata, owned by this WirePlumber process.
local nonce = os.getenv ("CIAYN_GATE_GUARD_NONCE") or ""
-- Global (script environment), so the object is not garbage-collected.
ciayn_guard_status = ImplMetadata (META)
local status = ciayn_guard_status

local function rescan ()
  local source = Plugin.find ("standard-event-source")
  if source ~= nil then
    source:call ("schedule-rescan", "linking")
  end
end

status:activate (Features.ALL, function (m, e)
  if e then
    -- Without the status object CiAYN cannot verify the guard: fail loudly;
    -- CiAYN then reports the activation as failed and keeps audio muted.
    log:warning ("CiAYN gate guard: status metadata not activated: " .. tostring (e))
    return
  end
  m:connect ("changed", function (m, subject, key, type, value)
    if subject == 0 and key == "disarm" and value == "1" and not disarmed then
      disarmed = true
      m:set (0, "state", "Spa:String", "disarmed")
      log:info ("disarmed by CiAYN")
      rescan ()
    end
  end)
  publish_held = function ()
    local items = {}
    for _, v in pairs (held) do
      table.insert (items, v)
    end
    table.sort (items)
    m:set (0, "held", "Spa:String", table.concat (items, ";"))
  end
  m:set (0, "state", "Spa:String", "armed")
  if ENABLE_ECHO then
    m:set (0, "active", "Spa:String", nonce .. " " .. VERSION)
  end
  log:info ("activation echo: " .. nonce .. " " .. VERSION)
end)

log:info ("CiAYN gate guard " .. VERSION .. " armed (hold " .. tostring (ENABLE_HOLD)
    .. ", veto " .. tostring (ENABLE_VETO) .. ", confine " .. tostring (ENABLE_CONFINE)
    .. ", confine-in-veto " .. tostring (CONFINE_IN_VETO) .. ")")
