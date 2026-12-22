/* Copyright (C) 2026 MaxHEN / ItsJokerZz */

#include "folders.hpp"
#include "external_symbols.hpp"
#include "hooked_funcs.hpp"
#include "ipc.hpp"
#include "shellui_runtime.hpp"
#include "toolbox_hero_ui.hpp"

#include <cJSON.hpp>

#include <max/detour.h>
#include <max/log.h>
#include <max/proc_query.h>
#include <max/version.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#if defined(PS5) || defined(__PROSPERO__)

namespace max::shellui::folders {
namespace {

constexpr char kCaptureJs[] = R"MAXJS(/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

(function (g) {
  function say(text) {
    g.__maxhenCapture = text;

    try {
      if (g.console && g.console.log)
        g.console.log("[MaxHEN] require " + text);
      else if (typeof g.nativeLoggingHook === "function")
        g.nativeLoggingHook("[MaxHEN] require " + text, 1);
    } catch (e) {}
  }

  var hermes = typeof g.HermesInternal !== "undefined";

  if (g.__maxhenRequire || g.__maxhenCapturing) {
    say("capture skipped, " +
        (g.__maxhenRequire ? "require already held" : "already capturing"));
    return;
  }

  var proto = g.Function && g.Function.prototype;
  var original = proto && proto.call;
  var limit = 4000;
  var calls = 0;
  var uncached = "";

  if (typeof original !== "function") {
    say("capture impossible, Function.prototype.call is " + typeof original);
    return;
  }

  function release(reason) {
    g.__maxhenCapturing = false;

    if (proto.call === hook)
      proto.call = original;

    say(reason + " after " + calls + " call(s)");
  }

  function hook() {
    calls++;

    if (!hermes && typeof g.__haul_application !== "undefined") {
      release("not needed, the bundle is haul,");
      return original.apply(this, arguments);
    }

    if (arguments.length === 4) {
      var module = arguments[1];
      var exports = arguments[2];
      var require = arguments[3];

      if (typeof require === "function" && module &&
          typeof module === "object" && module.exports === exports) {
        if (require.c && require.m) {
          g.__maxhenRequire = require;
          release("captured");
        } else if (!uncached) {
          uncached = "require without " + (require.c ? "" : "c") +
                     (require.c || require.m ? "" : " and ") +
                     (require.m ? "" : "m") + " seen, ";
        }
      }
    }

    if (calls >= limit && g.__maxhenCapturing)
      release((uncached || "") + "gave up");

    return original.apply(this, arguments);
  }

  g.__maxhenCapturing = true;
  proto.call = hook;

  if (proto.call !== hook) {
    g.__maxhenCapturing = false;
    say("could not replace Function.prototype.call");
  } else {
    say("capture armed on " + (hermes ? "Hermes" : "a non-Hermes engine") +
        ", console " + typeof g.console + ", logging hook " +
        typeof g.nativeLoggingHook);
  }
})(typeof globalThis !== "undefined" ? globalThis : this);
)MAXJS";
constexpr char kCoreJs[] = R"MAXJS(/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

(function (g) {
  if (g.__maxhen)
    return;

  var NX = g.__maxhen = {};
  var hasOwn = Object.prototype.hasOwnProperty;
  var access = null;
  var react = null;
  var watches = [];
  var loadsHooked = false;
  var handlers = [];
  var elementsHooked = false;
  var TRACE_LINE = 380;
  var TRACE_REPEAT = 3;
  var TRACE_EVERY = 50;
  var TRACE_LIMIT = 4000;

  NX.log = function (scope, text) {
    try {
      if (g.console && g.console.log)
        g.console.log("[MaxHEN] " + scope + " " + text);
    } catch (e) {}
  };

  NX.trace = function (scope, text) {
    text = String(text);

    if (text.length <= TRACE_LINE) {
      NX.log(scope, text);
      return;
    }

    var parts = Math.ceil(text.length / TRACE_LINE);

    for (var p = 0; p < parts; p++)
      NX.log(scope, "[" + (p + 1) + "/" + parts + "] " +
                        text.substr(p * TRACE_LINE, TRACE_LINE));
  };

  NX.tracer = function (scope) {
    var seen = {};
    var total = 0;

    return function (key, text) {
      var state = seen[key] || (seen[key] = {count: 0, last: null});

      state.count++;

      if (total >= TRACE_LIMIT ||
          (text === state.last && state.count > TRACE_REPEAT &&
           state.count % TRACE_EVERY !== 0))
        return;

      total++;
      state.last = text;
      NX.trace(scope, text + (state.count > 1 ? " (#" + state.count + ")" : "") +
                          (total === TRACE_LIMIT ? " (trace limit reached)" : ""));
    };
  };

  NX.show = function (value, max) {
    var text = null;

    max = max || 300;

    try {
      text = JSON.stringify(value, function (key, item) {
        if (typeof item === "function")
          return "<function>";

        if (typeof item === "string" && item.length > max)
          return item.substring(0, max) + "...";

        return item;
      });
    } catch (e) {}

    if (typeof text !== "string") {
      try {
        text = value && typeof value === "object"
                   ? "{" + NX.names(value).slice(0, 16).join(",") + "}"
                   : String(value);
      } catch (e) {
        text = "<unreadable>";
      }
    }

    return text.length > max
               ? text.substring(0, max) + "...(" + text.length + " chars)"
               : text;
  };

  NX.args = function (list) {
    var out = [];

    for (var i = 0; i < list.length; i++)
      out.push(NX.show(list[i], 120));

    return out.join("; ");
  };

  NX.summary = function (folders) {
    var out = [];

    for (var i = 0; i < folders.length; i++) {
      var titles = Array.prototype.slice.call(folders[i].titles);

      out.push(folders[i].name + "[" + titles.length + ": " +
               titles.slice(0, 6).join(",") + (titles.length > 6 ? ",..." : "") +
               "]" + (folders[i].icon ? "" : " (no icon)"));
    }

    return folders.length + " folder(s)" +
           (out.length ? ": " + out.join(" ") : "");
  };

  NX.names = function (object) {
    try {
      return Object.getOwnPropertyNames(object);
    } catch (e) {
      var out = [];

      try {
        for (var k in object)
          out.push(k);
      } catch (inner) {}

      return out;
    }
  };

  NX.has = function (object, name) {
    try {
      return hasOwn.call(object, name);
    } catch (e) {
      return false;
    }
  };

  NX.copy = function (source) {
    var out = {};

    for (var k in source)
      out[k] = source[k];

    return out;
  };

  function haulNames() {
    var names = ["__haul_application"];

    try {
      var keys = Object.getOwnPropertyNames(g);

      for (var i = 0; i < keys.length; i++)
        if (keys[i].indexOf("__haul_") === 0 && names.indexOf(keys[i]) < 0)
          names.push(keys[i]);
    } catch (e) {}

    return names;
  }

  function seedHaul() {
    var names = haulNames();

    for (var n = 0; n < names.length; n++) {
      var haul = g[names[n]];

      if (!haul || typeof haul.l !== "function")
        continue;

      var load = haul.l;
      var found = null;

      for (var s = 0; s < 5 && !found; s++) {
        try {
          load(s, function (module, exports, require) {
            found = require;
          });
        } catch (e) {}
      }

      if (found && found.c)
        return {kind: "haul", haul: haul, require: found, cache: found.c};
    }

    return null;
  }

  NX.access = function () {
    if (access)
      return access;

    var captured = g.__maxhenRequire;

    if (captured && captured.c)
      access = {kind: "webpack", require: captured, cache: captured.c};
    else
      access = seedHaul() || {kind: null};

    describeAccess(captured);

    return access;
  };

  function describeAccess(captured) {
    var text = "module access " + (access.kind || "none") + ", capture " +
               (g.__maxhenCapture || "not run") + ", engine " +
               (typeof g.HermesInternal === "undefined" ? "not Hermes" : "Hermes") +
               ", captured require " + typeof captured + ", haul " +
               typeof g.__haul_application + " (" + haulNames().join(",") +
               "), base_dll " + typeof g.base_dll;

    if (access.kind) {
      var ids = NX.names(access.cache);
      var ready = 0;
      var entry = ids.length ? access.cache[ids[0]] : null;

      for (var i = 0; i < ids.length; i++)
        if (access.cache[ids[i]] && access.cache[ids[i]].l)
          ready++;

      text += "; " + ids.length + " module(s) in the cache, " + ready +
              " marked loaded, entry keys " +
              (entry ? NX.names(entry).join(",") : "none") + ", " +
              (access.require.m ? NX.names(access.require.m).length : 0) +
              " defined";
    }

    NX.trace("core", text);
  }

  function loaded(cache, id, any) {
    var entry = cache[id];
    var exported = entry && (any || entry.l) && entry.exports;

    if (!exported || (typeof exported !== "object" && typeof exported !== "function"))
      return null;

    return exported;
  }

  function inspect(id) {
    var exported = loaded(access.cache, id, false);

    if (!exported)
      return;

    for (var w = 0; w < watches.length; w++) {
      var watch = watches[w];

      if (watch.seen[id] || !NX.has(exported, watch.name))
        continue;

      watch.seen[id] = true;
      watch.matched.push(id);
      NX.trace("core", "watch " + watch.name + " matched module " + id +
                           ", " + typeof exported[watch.name] + ", " +
                           NX.names(exported).length + " export(s)");

      try {
        watch.callback(exported, id);
      } catch (e) {
        NX.log("core", "watch " + watch.name + " failed in module " + id + ": " + e);
      }
    }
  }

  function scan() {
    var ids = NX.names(access.cache);

    for (var i = 0; i < ids.length; i++)
      inspect(ids[i]);
  }

  function hookLoads() {
    if (loadsHooked || access.kind !== "haul")
      return;

    loadsHooked = true;

    var load = access.haul.l;

    access.haul.l = function (id) {
      var result = load.apply(this, arguments);

      inspect(id);

      return result;
    };
  }

  NX.modules = function (test, dll) {
    var out = [];
    var a = NX.access();
    var cache = dll ? g.base_dll && g.base_dll.c : a.kind && a.cache;

    if (!cache)
      return out;

    var ids = NX.names(cache);

    for (var i = 0; i < ids.length; i++) {
      var exported = loaded(cache, ids[i], dll);

      try {
        if (exported && test(exported, ids[i]))
          out.push({id: ids[i], exports: exported});
      } catch (e) {}
    }

    return out;
  };

  NX.watch = function (name, callback) {
    var a = NX.access();

    if (!a.kind)
      return false;

    watches.push({name: name, callback: callback, seen: {}, matched: []});
    scan();
    hookLoads();

    return true;
  };

  NX.watching = function () {
    var out = [];
    var ids = access && access.kind ? NX.names(access.cache) : [];

    for (var w = 0; w < watches.length; w++) {
      var watch = watches[w];
      var late = [];

      for (var i = 0; i < ids.length; i++) {
        var exported = loaded(access.cache, ids[i], false);

        if (exported && !watch.seen[ids[i]] && NX.has(exported, watch.name))
          late.push(ids[i]);
      }

      out.push(watch.name + "=" +
               (watch.matched.length ? watch.matched.join(",") : "none") +
               (late.length ? " (in " + late.join(",") +
                                  " too, loaded later and not patched)"
                            : ""));
    }

    return ids.length + " module(s) in the cache, load hook " +
           (loadsHooked ? "on" : "off") + "; " + out.join("; ");
  };

  function isReact(ex) {
    return ex && typeof ex.createElement === "function" &&
           typeof ex.useState === "function" && typeof ex.memo === "function";
  }

  NX.react = function (hints) {
    if (react)
      return react;

    var a = NX.access();
    var candidates = [];

    try {
      if (a.kind)
        candidates.push(a.require(2));
    } catch (e) {}

    var dll = g.base_dll;
    var cache = dll && dll.c;
    var ids = cache ? NX.names(cache) : [];

    for (var i = 0; i < ids.length; i++)
      candidates.push(cache[ids[i]] && cache[ids[i]].exports);

    var source = "";

    for (var c = 0; c < candidates.length && !react; c++)
      if (isReact(candidates[c])) {
        react = candidates[c];
        source = "candidate " + c + " of " + candidates.length;
      }

    for (var h = 0; hints && h < hints.length && !react; h++)
      try {
        if (typeof dll === "function" && isReact(dll(hints[h]))) {
          react = dll(hints[h]);
          source = "hint " + hints[h];
        }
      } catch (e) {}

    NX.trace("core", "React " + (react ? "found as " + source
                                       : "missing among " + candidates.length +
                                             " candidate(s), base_dll " +
                                             typeof dll));

    return react;
  };

  NX.dllExport = function (name) {
    var dll = g.base_dll;
    var cache = dll && dll.c;
    var ids = cache ? NX.names(cache) : [];

    for (var i = 0; i < ids.length; i++) {
      var ex = cache[ids[i]] && cache[ids[i]].exports;

      if (ex && NX.has(ex, name))
        return ex;
    }

    return null;
  };

  NX.DROP = {};

  var MENU_LISTS = ["contextItems", "items", "globalItems", "gameCtaItems"];

  NX.withoutMenuItems = function (props, ids) {
    var next = null;

    for (var i = 0; i < MENU_LISTS.length; i++) {
      var list = props[MENU_LISTS[i]];

      if (!Array.isArray(list))
        continue;

      var kept = list.filter(function (item) {
        return !(item && typeof item === "object" &&
                 (ids[item.id] || ids[item.key]));
      });

      if (kept.length === list.length)
        continue;

      next = next || NX.copy(props);
      next[MENU_LISTS[i]] = kept;
    }

    return next;
  };

  var elementTrace = NX.tracer("core");

  function wrapElement(original) {
    var wrapper = function (type, props) {
      var next = props;

      if (props && typeof props === "object")
        for (var h = 0; h < handlers.length; h++) {
          var out = null;

          try {
            out = handlers[h](type, next);
          } catch (e) {
            elementTrace("handler|" + h,
                         "element handler " + h + " failed: " + e +
                             (e && e.stack
                                  ? " at " + String(e.stack).substring(0, 200)
                                  : ""));
          }

          if (out === NX.DROP)
            return null;

          if (out)
            next = out;
        }

      if (next === props)
        return original.apply(this, arguments);

      var args = Array.prototype.slice.call(arguments);

      args[1] = next;

      return original.apply(this, args);
    };

    wrapper.nexhen = true;

    return wrapper;
  }

  function hookElements() {
    if (elementsHooked)
      return true;

    var dll = g.base_dll;
    var cache = dll && dll.c;
    var ids = cache ? NX.names(cache) : [];
    var wrapped = 0;

    for (var i = 0; i < ids.length; i++) {
      var ex = cache[ids[i]] && cache[ids[i]].exports;

      if (!ex || typeof ex.jsx !== "function" || typeof ex.jsxs !== "function")
        continue;

      ["jsx", "jsxs"].forEach(function (which) {
        if (ex[which].nexhen)
          return;

        ex[which] = wrapElement(ex[which]);
        wrapped += ex[which].nexhen ? 1 : 0;
      });
    }

    elementsHooked = wrapped > 0;

    NX.log("core", "elements hooked in " + wrapped + " place(s), " +
                       ids.length + " base_dll module(s), base_dll " +
                       typeof dll);

    return elementsHooked;
  }

  NX.elements = function (handler) {
    handlers.push(handler);

    return hookElements();
  };
})(typeof globalThis !== "undefined" ? globalThis : this);
)MAXJS";
constexpr char kHomeJs[] = R"MAXJS(/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

(function (g) {
  var NX = g.__maxhen;
  var FOLDER_PREFIX = "maxhen-folder-";
  var LABEL_DIGITS = 9;
  var SPACE = "game";
  var SPACES = ["game", "media"];
  var HIDDEN = {NPXS40047: true, NPXS40056: true};
  var LIBRARY_TITLES = {game: "NPXS40071", media: "NPXS40139"};
  var LIBRARY_SCHEME = "pslibraryhub:";
  var LIBRARY_HUB = "pslibraryhub:main?space=";
  var FOLDER_PARAM = "maxhenFolder=";
  var SYNC_TAG = "[MaxHEN] folders sync ";
  var SYNC_INTERVAL = 500;
  var SYNC_DELAY = 1500;
  var HAUL = {list: 33, image: 552, viewer: 501, space: 818, select: 95,
              key: "experiencesBySpaceIdState"};
  var REFOCUS_DELAY = 500;
  var NUDGE_DELAY = 2000;
  var WATCH_REPORT = 5000;
  var WEBPACK = {list: 46, atom: 7};
  var LABEL_RETRY = 1000;
  var LABEL_TRIES = 10;
  var LIST_TRIES = 15;
  var TILE_LIMIT = 14;
  var LIST_RETRY_DELAY = 1000;
  var LABEL_BACK = {
    backgroundColor: "rgba(16, 16, 16, 0.8)",
    borderRadius: 6,
    paddingHorizontal: 10,
    paddingVertical: 2
  };
  var LABEL_BOX = {
    position: "absolute",
    left: -244,
    top: 68,
    width: 288,
    alignItems: "center"
  };
  var LABEL_SIZE = 24;

  function log(text) {
    if (NX)
      NX.log("folders", text);
  }

  if (!NX) {
    return;
  }

  var trace = NX.tracer("folders home");
  var access = NX.access();

  if (!access.kind) {
    log("no module access, skipped");
    return;
  }

  function readFolders(saved) {
    var out = [];

    if (saved && typeof saved.length === "number")
      for (var f = 0; f < saved.length; f++)
        if (saved[f] && typeof saved[f].name === "string" && saved[f].titles &&
            typeof saved[f].titles.length === "number")
          out.push({name: saved[f].name, titles: saved[f].titles,
                    icon: typeof saved[f].icon === "string" ? saved[f].icon : ""});

    return out;
  }

  var folders = readFolders(g.__maxhenFolders);
  var instance = g.__maxhenInstance || 0;
  var version = g.__maxhenFoldersVersion || 0;
  var versionAtom = null;
  var setters = [];
  var listPatched = false;
  var imagePatched = false;
  var optionsPatched = false;
  var rowLogged = {};
  var libraryHubs = {};
  var tiles = {};
  var seen = {};
  var bumpTimer = null;
  var foldedLists = {};
  var hubFocus = null;
  var lastFocus = null;
  var viewerPatched = false;
  var spacePatched = false;
  var focusDefault = null;
  var selectPatched = false;
  var wantedFocus = null;
  var resetVertical = null;
  var homeNudged = false;
  var hiddenFirst = {};

  log("starting on " + access.kind + ", instance " + instance + ", version " +
      version);
  trace("folders", NX.summary(folders));

  function isFolder(id) {
    return typeof id === "string" && id.indexOf(FOLDER_PREFIX) === 0;
  }

  function hide(list) {
    var out = null;

    for (var i = 0; i < list.length; i++)
      if (list[i] && HIDDEN[list[i].titleId]) {
        if (!out)
          out = list.slice(0, i);
      } else if (out) {
        out.push(list[i]);
      }

    return out || list;
  }

  function scheduleBump() {
    if (bumpTimer || typeof g.setTimeout !== "function")
      return;

    bumpTimer = g.setTimeout(function () {
      bumpTimer = null;

      for (var i = 0; i < setters.length; i++) {
        try {
          setters[i](bump);
        } catch (e) {
          log("row refresh failed: " + e);
        }
      }
    }, 0);
  }

  function remember(list, space) {
    var known = seen[space] || (seen[space] = {});
    var added = false;
    var fresh = [];

    for (var i = 0; i < list.length; i++)
      if (list[i] && !isFolder(list[i].id) &&
          typeof list[i].titleId === "string" && !known[list[i].titleId]) {
        known[list[i].titleId] = true;
        fresh.push(list[i].titleId);
        added = true;
      }

    if (fresh.length)
      NX.log("folders", "spaces " + space + " " + fresh.join(","));

    if (added && space !== SPACE)
      scheduleBump();
  }

  function onlyElsewhere(folder, space) {
    var titles = folder.titles;
    var elsewhere = false;

    if (space !== SPACE || !seen.media)
      return false;

    for (var i = 0; i < titles.length; i++) {
      if (seen.game && seen.game[titles[i]])
        return false;

      if (seen.media[titles[i]])
        elsewhere = true;
    }

    return elsewhere;
  }

  function describe(list) {
    var out = [];

    for (var i = 0; i < list.length; i++)
      out.push(list[i].titleId + " " + list[i].experienceName);

    return out.join(" | ");
  }

  function findLibraryHub(list, space) {
    var hub = LIBRARY_HUB + space;
    var tile = "missing";

    for (var i = 0; i < list.length; i++)
      if (list[i].titleId === LIBRARY_TITLES[space]) {
        tile = "at " + i + " with hub " + NX.show(list[i].hubUri, 200) +
               ", link " + NX.show(list[i].linkUri, 200);

        if (typeof list[i].hubUri === "string" &&
            list[i].hubUri.indexOf(LIBRARY_SCHEME) === 0)
          hub = list[i].hubUri;
      }

    trace("library|" + space,
          "library tile " + LIBRARY_TITLES[space] + " in the " + space +
              " row: " + tile);

    if (hub !== (libraryHubs[space] || LIBRARY_HUB + space))
      log("library hub " + hub);

    libraryHubs[space] = hub;
  }

  function folderHub(index, space) {
    var base = libraryHubs[space] || LIBRARY_HUB + space;
    var join = base.indexOf("?") === -1 ? "?" : "&";

    return base + join + "maxhenFolder=" +
           encodeURIComponent(folders[index].name) + "&maxhenTitles=" +
           folders[index].titles.join(",");
  }

  function folderTile(index, members, template, space) {
    var hub = folderHub(index, space);
    var count = members.length || folders[index].titles.length;
    var icon = folders[index].icon;
    var key = [template.id, count, hub, icon].join("|");
    var slot = space + index;
    var cached = tiles[slot];

    if (cached && cached.key === key &&
        (!members.length || cached.member === template))
      return cached.tile;

    var tile = NX.copy(template);

    tile.id = FOLDER_PREFIX + (space === SPACE ? "" : space + "-") + index;
    tile.experienceName = folders[index].name;
    tile.iconPath = {uri: icon};
    tile.hubUri = hub;
    tile.linkUri = null;

    if (!members.length && folders[index].titles.length)
      tile.titleId = folders[index].titles[0];

    trace("tile|" + slot,
          "folder tile " + tile.id + " '" + tile.experienceName + "' with " +
              members.length + " member(s) in the row, copied from " +
              template.titleId + " (hub " + NX.show(template.hubUri, 120) +
              ", link " + NX.show(template.linkUri, 120) + "), icon " +
              NX.show(icon, 120) + ", opens " + hub + ", tile keys " +
              NX.names(tile).join(","));

    tiles[slot] = {key: key, member: template, tile: tile};

    return tile;
  }

  function templateTile(list) {
    for (var i = 0; i < list.length; i++)
      if (list[i] && !isFolder(list[i].id))
        return list[i];

    return null;
  }

  function fold(source, space) {
    for (var i = 0; source && i < source.length; i++) {
      if (!source[i]) {
        delete foldedLists[space];
        return source;
      }
    }

    var out = foldList(source, space);

    if (out && out.length) {
      foldedLists[space] = out;

      if (space === SPACE)
        nudgeHome();
    } else {
      delete foldedLists[space];
    }

    return out;
  }

  function nudgeHome() {
    if (homeNudged || access.kind === "haul" ||
        typeof g.setTimeout !== "function")
      return;

    homeNudged = true;
    g.setTimeout(function () {
      if (lastFocus) {
        log("home already focused, no nudge needed");
        return;
      }

      if (!focusDefault) {
        log("home nudge skipped, space focus unavailable");
        return;
      }

      try {
        focusDefault(SPACE);
        log("home nudged to the " + SPACE + " space");
      } catch (e) {
        log("nudging the home failed: " + e);
      }
    }, NUDGE_DELAY);
  }

  function patchHubViewer(exports) {
    var original = exports && exports.useHubViewer;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var Recoil = null;
    var position = null;
    var visibility = null;

    try {
      Recoil = access.require(4);
      position = access.require(42).default;
      visibility = access.require(517).default;
    } catch (e) {
      log("vertical position atoms unavailable: " + e);
    }

    var wrapped = function () {
      var result = original.apply(this, arguments);

      if (Recoil && typeof Recoil.useRecoilCallback === "function" &&
          position && visibility)
        resetVertical = Recoil.useRecoilCallback(function (store) {
          return function () {
            store.set(position, "home");
            store.set(visibility, "visible");
          };
        }, []);

      if (result && typeof result.onFocus === "function") {
        var focus = result.onFocus;

        if (!focus.nexhenTracked)
          focus.nexhenTracked = function (event) {
            if (event && event.item && event.index !== -1)
              lastFocus = event;

            return focus.apply(this, arguments);
          };

        hubFocus = focus;
        result.onFocus = focus.nexhenTracked;
      }

      return result;
    };

    wrapped.nexhen = true;
    exports.useHubViewer = wrapped;

    if (exports.useHubViewer !== wrapped)
      log("hub viewer export could not be replaced");

    return true;
  }

  function experienceTitle(id, list) {
    if (Array.isArray(list))
      for (var i = 0; i < list.length; i++)
        if (list[i] && list[i].id === id && typeof list[i].titleId === "string")
          return list[i].titleId;

    var match = typeof id === "string" && /[A-Z]{4}[0-9]{5}/.exec(id);

    return match ? match[0] : "";
  }

  function folderHolding(titleId, experiences) {
    for (var i = 0; i < experiences.length; i++) {
      var id = experiences[i] && experiences[i].id;

      if (!isFolder(id))
        continue;

      var index = parseInt(id.replace(/^.*[^0-9]/, ""), 10);
      var folder = folders[index];

      if (folder && folder.titles.indexOf(titleId) !== -1)
        return id;
    }

    return "";
  }

  function foldedSelection(args) {
    var experiences = args.experiences;

    if (!Array.isArray(experiences) || !folders.length)
      return "";

    var present = {};

    for (var i = 0; i < experiences.length; i++)
      if (experiences[i])
        present[experiences[i].id] = true;

    var wanted = [args.selectedExperienceId, args.fallbackId];

    for (var w = 0; w < wanted.length; w++) {
      var id = wanted[w];

      if (!id || present[id])
        continue;

      var titleId = experienceTitle(id, args.prevExperiences);
      var folder = titleId && folderHolding(titleId, experiences);

      if (folder) {
        trace("select|" + id,
              "focus for " + id + " moved to its folder " + folder);
        return folder;
      }
    }

    return "";
  }

  function shiftedFallback(args) {
    var experiences = args.experiences;

    if (args.prevExperiences !== undefined || !Array.isArray(experiences) ||
        experiences.length < 2 || !experiences[0] || !experiences[1] ||
        args.fallbackId !== experiences[1].id)
      return null;

    for (var space in hiddenFirst) {
      var row = foldedLists[space];

      if (hiddenFirst[space] && row && row[0] &&
          row[0].id === experiences[0].id) {
        var out = NX.copy(args);

        out.fallbackId = experiences[0].id;
        trace("fallback|" + space, "default focus in " + space +
                                       " moved to the first tile " +
                                       experiences[0].id);

        return out;
      }
    }

    return null;
  }

  function patchSelectedExperience(exports) {
    var original = exports && exports.findSelectedExperienceId;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var wrapped = function (args) {
      var id = wantedFocus;

      if (id && args && Array.isArray(args.experiences)) {
        wantedFocus = null;

        for (var i = 0; i < args.experiences.length; i++)
          if (args.experiences[i] && args.experiences[i].id === id) {
            log("space focus moved to new folder " + id);
            return id;
          }

        log("new folder " + id + " is not in the experiences yet");
      }

      var folded = args && foldedSelection(args);

      if (folded)
        return folded;

      var shifted = args && shiftedFallback(args);

      if (shifted) {
        var call = Array.prototype.slice.call(arguments);

        call[0] = shifted;

        return original.apply(this, call);
      }

      return original.apply(this, arguments);
    };

    wrapped.nexhen = true;

    try {
      Object.defineProperty(exports, "findSelectedExperienceId",
                            {value: wrapped, configurable: true,
                             writable: true, enumerable: true});
    } catch (e) {
      exports.findSelectedExperienceId = wrapped;
    }

    return exports.findSelectedExperienceId === wrapped;
  }

  function patchSpaceFocus(exports) {
    var original = exports && exports.useSpaceFocus;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var wrapped = function () {
      var result = original.apply(this, arguments);

      if (result && typeof result.focusSpaceDefaultPosition === "function")
        focusDefault = result.focusSpaceDefaultPosition;

      return result;
    };

    wrapped.nexhen = true;
    exports.useSpaceFocus = wrapped;

    if (exports.useSpaceFocus !== wrapped)
      log("space focus export could not be replaced");

    return true;
  }

  function snapshotIds() {
    var out = {};

    for (var space in foldedLists) {
      out[space] = {};

      for (var i = 0; i < foldedLists[space].length; i++)
        out[space][foldedLists[space][i].id] = true;
    }

    return out;
  }

  function createdFolder(before) {
    for (var s in foldedLists)
      for (var i = 0; i < foldedLists[s].length; i++) {
        var id = foldedLists[s][i].id;

        if (isFolder(id) &&!(before[s] && before[s][id]))
          return {space: s, id: id};
      }

    return null;
  }

  function restoreSpace(space, created) {
    if (!focusDefault) {
      log("space focus unavailable");
      return;
    }

    try {
      if (created) {
        wantedFocus = created.id;
        space = created.space;
      }

      focusDefault(space);
      log("space focus restored for " + space);
    } catch (e) {
      log("restoring the space focus failed: " + e);
    }
  }

  function refocusHub(before) {
    if (resetVertical) {
      try {
        resetVertical();
        log("home layout reset");
      } catch (e) {
        log("resetting the home layout failed: " + e);
      }
    }

    if (!hubFocus || !lastFocus || !lastFocus.item)
      return;

    var previous = lastFocus;
    var space = SPACE;

    for (var s in before)
      if (before[s][previous.item.id])
        space = s;

    var created = createdFolder(before);

    restoreSpace(space, created);

    if (created)
      return;

    var list = foldedLists[space];

    if (!list || !list.length)
      return;

    var index = list.findIndex(function(tile) {
      return tile && tile.id === previous.item.id;
    });
    if (index < 0)
      index = Math.max(0, Math.min(previous.index, list.length - 1));
    var item = list[index];

    if (!item || (item === previous.item && index === previous.index))
      return;

    log("focus moved from " + previous.item.id + " to " + item.id +
        " at tile " + index);

    lastFocus = {item: item, index: index};

    try {
      hubFocus({item: item, index: index});
    } catch (e) {
      log("refocusing the hub failed: " + e);
    }
  }

  var tileLimit = 0;

  function homeTileLimit() {
    if (tileLimit)
      return tileLimit;

    var found = NX.modules(function (exports) {
      return typeof exports.DEFAULT_MAX_TILES === "number" &&
             exports.DEFAULT_MAX_TILES > 0;
    });

    tileLimit = found.length ? found[0].exports.DEFAULT_MAX_TILES : TILE_LIMIT;
    log("home row holds " + tileLimit + " tile(s)" +
        (found.length ? " (module " + found[0].id + ")" : " (default)"));

    return tileLimit;
  }

  var surplus = {};

  function folderTitleCount() {
    var count = 0;

    for (var i = 0; i < folders.length; i++)
      count += folders[i].titles.length;

    return count;
  }

  function widenLoader(loader) {
    var loadMany = loader.loadMany;

    loader.loadMany = function (keys) {
      var extra = folderTitleCount();

      if (!extra || !Array.isArray(keys)) {
        surplus = {};
        return loadMany.apply(this, arguments);
      }

      var asked = {};
      var wider = [];

      for (var i = 0; i < keys.length; i++) {
        var key = keys[i];

        if (!key || typeof key.maxTiles !== "number") {
          wider.push(key);
          continue;
        }

        var copy = NX.copy(key);

        copy.maxTiles = key.maxTiles + extra;
        asked[key.id] = key.maxTiles;
        wider.push(copy);
      }

      return loadMany.call(this, wider).then(function (lists) {
        var counts = {};

        for (var j = 0; j < wider.length; j++) {
          var id = wider[j] && wider[j].id;

          if (asked.hasOwnProperty(id) && Array.isArray(lists[j]))
            counts[id] = Math.max(0, lists[j].length - asked[id]);
        }

        surplus = counts;
        trace("widen", "asked for " + extra + " more tile(s) so titles " +
                           "past the row can take the place of folder " +
                           "members, got " + NX.show(counts, 80));

        return lists;
      });
    };
  }

  function patchLoader(exports) {
    var original = exports && exports.default;

    if (typeof original !== "function")
      return false;

    if (original.nexhen)
      return true;

    var make = function () {
      var loader = original.apply(this, arguments);

      if (loader && typeof loader.loadMany === "function")
        widenLoader(loader);

      return loader;
    };

    make.nexhen = true;
    exports.default = make;

    return exports.default === make;
  }

  function fitRow(out, space, limit) {
    var dropped = [];

    for (var r = out.length - 1; out.length > limit && r >= 0; r--)
      if (!isFolder(out[r].id) && out[r].titleId !== LIBRARY_TITLES[space])
        dropped.push(out.splice(r, 1)[0].titleId);

    for (var f = out.length - 1; out.length > limit && f >= 0; f--)
      if (isFolder(out[f].id))
        dropped.push(out.splice(f, 1)[0].experienceName);

    if (dropped.length)
      trace("fit|" + space, space + " row kept to " + limit +
                                " tile(s), left out " + dropped.join(","));

    return out;
  }

  function foldList(source, space) {
    if (!source || !source.length)
      return source;

    var list = hide(source);

    hiddenFirst[space] = !!(source[0] && HIDDEN[source[0].titleId]);

    remember(list, space);

    if (!folders.length) {
      trace("fold|" + space, space + " row: " + list.length +
                                 " tile(s), no folders saved");
      return list;
    }

    if (!rowLogged[space]) {
      rowLogged[space] = true;
      log(space + " row " + describe(list));
    }

    findLibraryHub(list, space);

    var owner = {};

    for (var i = 0; i < folders.length; i++)
      for (var t = 0; t < folders[i].titles.length; t++)
        if (!owner.hasOwnProperty(folders[i].titles[t]))
          owner[folders[i].titles[t]] = i;

    var members = [];
    var out = [];

    for (var m = 0; m < folders.length; m++)
      members.push([]);

    for (var j = 0; j < list.length; j++) {
      var item = list[j];

      if (isFolder(item.id))
        continue;

      if (item.titleId === LIBRARY_TITLES[space] ||
          !owner.hasOwnProperty(item.titleId)) {
        out.push(item);
        continue;
      }

      var index = owner[item.titleId];

      if (!members[index].length)
        out.push(index);

      members[index].push(item);
    }

    var template = templateTile(list);

    if (!template) {
      trace("fold|" + space, space + " row: " + list.length +
                                 " tile(s), none to copy a folder tile from");
      return list;
    }

    for (var p = 0; p < folders.length; p++)
      if (!members[p].length && space === SPACE &&
          !onlyElsewhere(folders[p], space))
        out.push(p);

    for (var k = 0; k < out.length; k++)
      if (typeof out[k] === "number")
        out[k] = folderTile(out[k], members[out[k]],
                            members[out[k]].length ? members[out[k]][0]
                                                   : template,
                            space);

    var library = -1;

    for (var l = 0; l < out.length; l++)
      if (out[l] && out[l].titleId === LIBRARY_TITLES[space]) {
        library = l;
        break;
      }

    if (library !== -1) {
      var before = out.slice(0, library);
      var after = [];

      for (var a = library + 1; a < out.length; a++)
        if (isFolder(out[a].id))
          before.push(out[a]);
        else
          after.push(out[a]);

      out = before.concat([out[library]], after);
    }

    out = fitRow(out, space,
                 Math.max(homeTileLimit(),
                          source.length - (surplus[space] || 0)));
    library = -1;

    for (var c = 0; c < out.length; c++)
      if (out[c].titleId === LIBRARY_TITLES[space]) {
        library = c;
        break;
      }

    var sizes = [];
    var made = 0;

    for (var q = 0; q < folders.length; q++)
      sizes.push(folders[q].name + ":" + members[q].length);

    for (var n = 0; n < out.length; n++)
      if (isFolder(out[n].id))
        made++;

    trace("fold|" + space,
          space + " row: " + source.length + " tile(s) in, " +
              (source.length - list.length) + " hidden, " + made +
              " folder tile(s), " + out.length + " out [" + sizes.join(", ") +
              "], library tile " + (library === -1 ? "missing" : "at " + library));

    return out;
  }

  function patchListRecoil(exports) {
    var original = exports && exports.default;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var probe = original({spaceId: SPACE});

    if (!probe || String(probe.key).indexOf(HAUL.key) !== 0) {
      log("module " + HAUL.list + " is not the tile list, skipped");
      return false;
    }

    var Recoil = access.require(4);

    if (!Recoil || typeof Recoil.atom !== "function" ||
        typeof Recoil.selectorFamily !== "function")
      return false;

    versionAtom = Recoil.atom({
      key: "maxhenFoldersVersion",
      default: 0,
      effects_UNSTABLE: [function (effect) {
        setters.push(effect.setSelf);
      }]
    });

    var family = Recoil.selectorFamily({
      key: "nexhenExperiencesBySpaceId",
      get: function (param) {
        return function (state) {
          var list = state.get(original(param));

          if (!param || SPACES.indexOf(param.spaceId) === -1)
            return list;

          state.get(versionAtom);

          return fold(list, param.spaceId);
        };
      },
      set: function (param) {
        return function (state, value) {
          state.set(original(param), value);
        };
      }
    });

    family.nexhen = true;
    exports.default = family;

    if (exports.default !== family)
      log("module " + HAUL.list + " default export could not be replaced");

    return true;
  }

  function patchListJotai(exports, jotai, id) {
    var original = exports && exports.default;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function") {
      log("module " + id + " has no default function, skipped");
      return false;
    }

    var probe = original(SPACE);

    if (!jotai || typeof jotai.atom !== "function" || !probe ||
        !Array.isArray(probe.init) || typeof probe.write !== "function") {
      log("module " + id + " is not the tile list, skipped: atom maker " +
          typeof (jotai && jotai.atom) + ", probe " +
          (probe && typeof probe === "object" ? NX.names(probe).join(",")
                                              : NX.show(probe, 80)));
      return false;
    }

    versionAtom = jotai.atom(0);
    versionAtom.onMount = function (setAtom) {
      setters.push(setAtom);

      return function () {
        var at = setters.indexOf(setAtom);

        if (at !== -1)
          setters.splice(at, 1);
      };
    };

    var derived = {};
    var family = function (param) {
      trace("family|" + NX.show(param, 60),
            "tile list asked for " + NX.show(param, 60));

      if (SPACES.indexOf(param) === -1)
        return original(param);

      if (!derived[param]) {
        var source = original(param);

        derived[param] = jotai.atom(function (get) {
          get(versionAtom);

          var list = get(source);

          if (!Array.isArray(list))
            trace("list|" + param, param + " list is not an array: " +
                                       NX.show(list, 120));

          return Array.isArray(list) ? fold(list, param) : list;
        }, function (get, set, update) {
          set(source, update);
        });
      }

      return derived[param];
    };

    for (var k in original)
      family[k] = original[k];

    family.nexhen = true;
    exports.default = family;

    if (exports.default !== family)
      log("module " + id + " default export could not be replaced");

    return true;
  }

  function folderLabel(testID) {
    var tail = testID.substring(("experience-switcher-" + FOLDER_PREFIX).length);
    var dash = tail.lastIndexOf("-");
    var number = parseInt(dash === -1 ? tail : tail.substring(dash + 1), 10);
    var text = String((isNaN(number) ? 0 : number) + 1);

    while (text.length < LABEL_DIGITS)
      text = "0" + text;

    return text;
  }

  var labelStyled = false;
  var labelStyle = null;
  var labelDrawn = false;
  var labelGate = null;
  var labelFades = [];

  function isNative(exports) {
    return NX.has(exports, "Text") && NX.has(exports, "View") &&
           NX.has(exports, "StyleSheet") && NX.has(exports, "Animated");
  }

  function isLabelSwitch(exports) {
    return exports.default && exports.default.key === "showTitleId";
  }

  function labelFor(experience) {
    if (typeof experience.id === "string" &&
        experience.id.indexOf(FOLDER_PREFIX) === 0)
      return folderLabel("experience-switcher-" + experience.id);

    return typeof experience.titleId === "string" ? experience.titleId : "";
  }

  function homeFade(native, styles) {
    for (var i = 0; i < labelFades.length; i++)
      if (labelFades[i].styles === styles)
        return labelFades[i].fade;

    var fade = null;

    try {
      var flat = native.StyleSheet.flatten(styles.translateTitle);
      var source = flat.transform[0].translateX._parent;

      if (source && typeof source.interpolate === "function")
        fade = {opacity: source.interpolate({inputRange: [0, 1],
                                             outputRange: [1, 0],
                                             extrapolate: "clamp"})};
    } catch (e) {}

    labelFades.push({styles: styles, fade: fade});
    log("title ID label " + (fade ? "fades" : "stays") + " when the hub opens");

    return fade;
  }

  function labelText(id) {
    var versions = g.__maxhenVersions;

    return versions && typeof versions[id] === "string"
               ? id + "  v" + versions[id] : id;
  }

  function isJotaiLabelSwitch(exports) {
    var atom = exports.default;

    return atom && typeof atom.read === "function" &&
           String(atom.read).indexOf("isHomeTitleIdDisplayEnabled") !== -1;
  }

  function hasAtomValue(exports) {
    return typeof exports.useAtomValue === "function";
  }

  function labelSwitchReader() {
    var recoil = access.require(4);
    var found = NX.modules(isLabelSwitch);

    if (recoil && typeof recoil.useRecoilValueLoadable === "function" &&
        found.length) {
      var recoilShown = found[0].exports.default;

      return function () {
        var state = recoil.useRecoilValueLoadable(recoilShown);

        return state.state === "hasValue" && !!state.contents;
      };
    }

    var jotai = NX.modules(hasAtomValue);
    var switches = NX.modules(isJotaiLabelSwitch);

    if (!jotai.length || !switches.length)
      return null;

    var useAtomValue = jotai[0].exports.useAtomValue;
    var jotaiShown = switches[0].exports.default;
    var reader = function () {
      return !!useAtomValue(jotaiShown);
    };

    reader.suspends = true;

    return reader;
  }

  function labelGateFor(React, native) {
    if (labelGate)
      return labelGate;

    var shown = labelSwitchReader();

    if (!shown)
      return null;

    var sizes = (access.require(5) || {}).FontSizePS;
    var text = {
      color: "#ffffff",
      fontSize: sizes && typeof sizes.SizeSmall === "number" ? sizes.SizeSmall
                                                             : LABEL_SIZE,
      fontWeight: "bold",
      textAlign: "center"
    };

    log("title ID label font size " + text.fontSize);

    var label = function (props) {
      if (!shown())
        return null;

      if (!labelDrawn) {
        labelDrawn = true;
        log("title ID drawn under the focused tile, first " + props.id);
      }

      return React.createElement(
          native.View, {style: LABEL_BACK},
          React.createElement(native.Text,
                              {numberOfLines: 1, style: text},
                              labelText(props.id)));
    };

    labelGate = shown.suspends
                    ? function (props) {
                        return React.createElement(
                            React.Suspense, {fallback: null},
                            React.createElement(label, props));
                      }
                    : label;

    return labelGate;
  }

  function stripLabel(React, create, props, made) {
    var native = access.require(1);
    var id = labelFor(props.experience);

    if (!native || !isNative(native) || !id)
      return made;

    var Gate = labelGateFor(React, native);

    if (!Gate)
      return made;

    var key = made && made.key !== null && made.key !== undefined
                  ? made.key : "nexhen-" + props.index;

    return create(
        React.Fragment, {key: key}, made,
        create(native.Animated.View,
               {pointerEvents: "none",
                style: [LABEL_BOX, props.animatedStyles["fadeIn" + props.index]]},
               create(native.Animated.View,
                      {style: homeFade(native, props.animatedStyles)},
                      create(Gate, {id: id}))));
  }

  function untagged(props) {
    var experience = props && props.experience;

    if (!props.animatedStyles || !experience || !isFolder(experience.id) ||
        !experience.titleId)
      return null;

    var next = NX.copy(props);

    next.experience = NX.copy(experience);
    next.experience.titleId = "";
    trace("untagged", "folder titles drawn without a platform tag");

    return next;
  }

  function plateLabels() {
    var React = access.require(2);
    var create = React && React.createElement;

    if (typeof create !== "function")
      return false;

    if (create.nexhenLabel)
      return true;

    var wrapped = function (type, props) {
      if (props && labelStyle && props.style === labelStyle)
        return null;

      var plain = props && untagged(props);
      var args = arguments;

      if (plain) {
        args = Array.prototype.slice.call(arguments);
        args[1] = plain;
        props = plain;
      }

      var made = create.apply(this, args);

      if (!props || !props.animatedStyles || !props.experience ||
          typeof props.index !== "number")
        return made;

      try {
        return stripLabel(React, create, props, made);
      } catch (e) {
        log("title ID label failed: " + e);

        return made;
      }
    };

    wrapped.nexhenLabel = true;

    try {
      React.createElement = wrapped;

      if (React.default && React.default.createElement === create)
        React.default.createElement = wrapped;
    } catch (e) {}

    return React.createElement === wrapped;
  }

  function isTileStyle(exports) {
    var styles = exports.default;

    return styles && typeof styles === "object" &&
           NX.has(styles, "titleId") && NX.has(styles, "imageWrapper") &&
           NX.has(styles, "image");
  }

  function styleLabel() {
    if (labelStyled)
      return true;

    var found = NX.modules(isTileStyle);

    for (var i = 0; i < found.length; i++) {
      var styles = found[i].exports.default;

      if (access.haul) {
        labelStyle = styles.titleId;
        labelStyled = plateLabels();
        log(labelStyled ? "title ID label moved under the tile, module " +
                              found[i].id
                        : "title ID label could not hook elements");

        continue;
      }

      try {
        styles.titleId = [styles.titleId, LABEL_BACK];
      } catch (e) {}

      if (styles.titleId && styles.titleId[1] === LABEL_BACK) {
        labelStyled = true;
        log("title ID background added in module " + found[i].id);
      } else {
        log("title ID style in module " + found[i].id +
            " could not be replaced");
      }
    }

    return labelStyled;
  }

  function styleLabelLater(left) {
    if (styleLabel())
      return;

    if (left <= 0 || typeof g.setTimeout !== "function") {
      log("title ID style not found, labels keep no background");
      return;
    }

    g.setTimeout(function () {
      styleLabelLater(left - 1);
    }, LABEL_RETRY);
  }

  function patchImage(exports) {
    var Original = exports && exports.default;

    if (Original && Original.nexhen)
      return true;

    if (!Original)
      return false;

    var React = access.require(2);
    var folderTest = "experience-switcher-" + FOLDER_PREFIX;
    var Wrapped = React.memo(function (props) {
      if (typeof props.testID !== "string" ||
          props.testID.indexOf(folderTest) !== 0)
        return React.createElement(Original, props);

      var next = NX.copy(props);

      next.titleId = folderLabel(props.testID);

      return React.createElement(Original, next);
    });

    Wrapped.nexhen = true;
    exports.default = Wrapped;

    if (exports.default !== Wrapped)
      log("tile image export could not be replaced");

    return true;
  }

  var HIDDEN_MENU = {MENU_ID_ADD_TO_PLAYLIST_MENU: true};

  function labelElement(type, props) {
    var plain = untagged(props);

    if (plain)
      return plain;

    var trimmed = NX.withoutMenuItems(props, HIDDEN_MENU);

    if (trimmed) {
      trace("gamelist", "removed Add to Game List from an options menu");
      return trimmed;
    }

    var id = props.testID;

    if (typeof id !== "string" ||
        id.indexOf("experience-switcher-" + FOLDER_PREFIX) !== 0 ||
        props.titleId === folderLabel(id))
      return null;

    var next = NX.copy(props);

    next.titleId = folderLabel(id);

    return next;
  }

  function patchOptions(exports) {
    var original = exports && exports.useTileOptionsMenu;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var wrapped = function (options) {
      var result = original.apply(this, arguments);
      var hub = options && options.hubUri;

      if (!result || typeof result.onOptionsKeyDown !== "function" ||
          typeof hub !== "string" || hub.indexOf(FOLDER_PARAM) === -1)
        return result;

      var out = NX.copy(result);
      var press = result.onOptionsKeyDown;

      out.onOptionsKeyDown = function () {
        log("options " + options.titleId);

        return press.apply(this, arguments);
      };

      return out;
    };

    wrapped.nexhen = true;
    exports.useTileOptionsMenu = wrapped;

    if (exports.useTileOptionsMenu !== wrapped)
      log("tile options export could not be replaced");

    return true;
  }

  function startHaul() {
    var load = access.haul.l;

    function apply(id) {
      var entry = access.cache[id];

      if (!entry || !entry.l)
        return;

      try {
        if (id === HAUL.list && !listPatched) {
          listPatched = patchListRecoil(entry.exports);
          log("tile list " + (listPatched ? "patched" : "not patched"));
        }

        if (id === HAUL.image && listPatched && !imagePatched) {
          imagePatched = patchImage(entry.exports);
          log("tile image " + (imagePatched ? "patched" : "not patched"));
        }

        if (id === HAUL.viewer && !viewerPatched) {
          viewerPatched = patchHubViewer(entry.exports);
          log("hub viewer " + (viewerPatched ? "patched" : "not patched"));
        }

        if (id === HAUL.select && !selectPatched) {
          selectPatched = patchSelectedExperience(entry.exports);
          log("selected experience " +
              (selectPatched ? "patched" : "not patched"));
        }

        if (id === HAUL.space && !spacePatched) {
          spacePatched = patchSpaceFocus(entry.exports);
          log("space focus " + (spacePatched ? "patched" : "not patched"));
        }
      } catch (e) {
        log("patching module " + id + " failed: " + e);
      }
    }

    function applyAll() {
      apply(HAUL.list);
      apply(HAUL.image);
      apply(HAUL.viewer);
      apply(HAUL.space);
      apply(HAUL.select);
    }

    function discoverLater(tries) {
      if (listPatched || !tries || typeof g.setTimeout !== "function")
        return;

      g.setTimeout(function () {
        if (listPatched)
          return;

        try {
          listPatched = discoverList();
        } catch (e) {
          log("looking for the tile list failed: " + e);
        }

        if (!listPatched) {
          discoverLater(tries - 1);
          return;
        }

        log("tile list patched");
        imagePatched = imagePatched || NX.elements(labelElement);
        log("tile image " + (imagePatched ? "patched" : "not patched"));
        styleLabelLater(LABEL_TRIES);
      }, LIST_RETRY_DELAY);
    }

    access.haul.l = function (id) {
      var result = load.apply(this, arguments);

      if (id === HAUL.list || id === HAUL.image || id === HAUL.viewer ||
          id === HAUL.space || id === HAUL.select)
        applyAll();

      if (id === HAUL.image)
        styleLabel();

      return result;
    };

    applyAll();
    styleLabel();
    discoverLater(LIST_TRIES);
  }

  function requireQuiet(id) {
    try {
      return access.require(id);
    } catch (e) {
      return null;
    }
  }

  function describeModule(id) {
    try {
      var exported = requireQuiet(id);

      if (!exported)
        return "module " + id + " is missing";

      var names = NX.names(exported);

      return "module " + id + " exports " + names.length + " name(s) " +
             names.slice(0, 8).join(",") + ", default is " +
             typeof exported.default;
    } catch (e) {
      return "module " + id + " is unreadable: " + e;
    }
  }

  function isAtomFamily(exports) {
    var family = exports.default;

    return typeof family === "function" &&
           typeof family.remove === "function" &&
           typeof family.setShouldRemove === "function";
  }

  function isListFamily(exports) {
    if (!isAtomFamily(exports))
      return false;

    var probe = exports.default(SPACE);

    return !!probe && Array.isArray(probe.init) &&
           typeof probe.write === "function";
  }

  function isJotai(exports) {
    return typeof exports.atom === "function" &&
           typeof exports.Provider !== "undefined";
  }

  function discoverList() {
    var jotai = NX.modules(isJotai);

    if (!jotai.length)
      jotai = NX.modules(isJotai, true);

    var families = NX.modules(isAtomFamily);
    var lists = NX.modules(isListFamily);
    var ids = [];

    for (var i = 0; i < lists.length; i++)
      ids.push(lists[i].id);

    log("modules scanned: " + families.length + " atom families, " +
        lists.length + " list families (" + ids.join(",") + "), jotai " +
        (jotai.length ? "in module " + jotai[0].id : "missing"));

    if (lists.length !== 1 || !jotai.length)
      return false;

    log("tile list found in module " + lists[0].id);

    return patchListJotai(lists[0].exports, jotai[0].exports, lists[0].id);
  }

  function startWebpack() {
    try {
      listPatched = patchListJotai(requireQuiet(WEBPACK.list),
                                   requireQuiet(WEBPACK.atom), WEBPACK.list);
    } catch (e) {
      log("patching module " + WEBPACK.list + " failed: " + e);
    }

    if (!listPatched) {
      log(describeModule(WEBPACK.list));

      try {
        listPatched = discoverList();
      } catch (e) {
        log("looking for the tile list failed: " + e);
      }
    }

    log("tile list " + (listPatched ? "patched" : "not patched"));

    imagePatched = NX.elements(labelElement);
    log("tile image " + (imagePatched ? "patched" : "not patched"));
    styleLabelLater(LABEL_TRIES);
  }

  NX.watch("useTileOptionsMenu", function (exports, id) {
    try {
      optionsPatched = patchOptions(exports) || optionsPatched;
      log("tile options " + (optionsPatched ? "patched" : "not patched") +
          " in module " + id);
    } catch (e) {
      log("patching tile options failed: " + e);
    }
  });

  NX.watch("BROKEN_HUB_URI", function (exports, id) {
    try {
      log("tile fetch " + (patchLoader(exports) ? "widened" : "not widened") +
          " in module " + id);
    } catch (e) {
      log("widening the tile fetch failed: " + e);
    }
  });

  NX.watch("useHubViewer", function (exports, id) {
    try {
      viewerPatched = patchHubViewer(exports) || viewerPatched;
      log("hub viewer " + (viewerPatched ? "patched" : "not patched") +
          " in module " + id);
    } catch (e) {
      log("patching the hub viewer failed: " + e);
    }
  });

  NX.watch("findSelectedExperienceId", function (exports, id) {
    try {
      selectPatched = patchSelectedExperience(exports) || selectPatched;
      log("selected experience " + (selectPatched ? "patched" : "not patched") +
          " in module " + id);
    } catch (e) {
      log("patching the selected experience failed: " + e);
    }
  });

  NX.watch("useSpaceFocus", function (exports, id) {
    try {
      spacePatched = patchSpaceFocus(exports) || spacePatched;
      log("space focus " + (spacePatched ? "patched" : "not patched") +
          " in module " + id);
    } catch (e) {
      log("patching the space focus failed: " + e);
    }
  });

  if (access.kind === "haul")
    startHaul();
  else
    startWebpack();

  function bump(value) {
    return value + 1;
  }

  var syncTimer = null;
  var syncSaved = null;
  var syncNext = 0;

  function applySync() {
    syncTimer = null;

    var before = snapshotIds();

    folders = readFolders(syncSaved);
    tiles = {};
    version = syncNext;
    trace("sync", "applying version " + syncNext + ": " + NX.summary(folders));

    for (var i = 0; i < setters.length; i++) {
      try {
        setters[i](bump);
      } catch (e) {
        log("refresh after sync failed: " + e);
      }
    }

    if (typeof g.setTimeout === "function")
      g.setTimeout(function () {
        refocusHub(before);
      }, REFOCUS_DELAY);

    log("synced version " + syncNext + ", " + folders.length + " folder(s), " +
        setters.length + " row(s) refreshed");
  }

  g.__maxhenFoldersSync = function (saved, next) {
    trace("asked",
          "version " + next + " arrived with " +
              (saved && typeof saved.length === "number" ? saved.length
                                                         : NX.show(saved, 60)) +
              " folder(s), timer " + (syncTimer ? "running" : "idle"));
    syncSaved = saved;
    syncNext = next;
    version = next;

    if (typeof g.setTimeout !== "function") {
      applySync();
      return;
    }

    if (!syncTimer)
      syncTimer = g.setTimeout(applySync, SYNC_DELAY);
  };

  if (instance && typeof g.setInterval === "function")
    g.setInterval(function () {
      if (g.console && g.console.log)
        g.console.log(SYNC_TAG + instance + " " + version);
    }, SYNC_INTERVAL);

  log("ready on " + access.kind + ", list " +
      (listPatched ? "patched" : access.kind === "haul" ? "waiting" : "missed") +
      ", image " +
      (imagePatched ? "patched" : "waiting") + ", options " +
      (optionsPatched ? "patched" : "waiting") + ", " + folders.length +
      " saved folder(s)");
  trace("watching", "watching at start: " + NX.watching());

  if (typeof g.setTimeout === "function")
    g.setTimeout(function () {
      trace("watching", "watching after " + WATCH_REPORT + " ms: " +
                            NX.watching() + "; list " + listPatched +
                            ", image " + imagePatched + ", options " +
                            optionsPatched + ", viewer " + viewerPatched +
                            ", space focus " + spacePatched + ", " +
                            setters.length + " row setter(s)");
    }, WATCH_REPORT);
})(typeof globalThis !== "undefined" ? globalThis : this);
)MAXJS";
constexpr char kLibraryJs[] = R"MAXJS(/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

(function (g) {
  var NX = g.__maxhen;
  var ACCESSOR_MODULE = 556;
  var CONCEPT_MODULE = 553;
  var HUB_CONTEXT_MODULE = 71;
  var PAGE = 1024;
  var HAUL_REACT = "ivGQtwpr";
  var HAUL_REACT_NATIVE_PS = "COfhp+aU";
  var LABELS = ["msgid_console_storage_num", "msgid_extended_storage_num"];
  var TITLE_LABELS = ["msgid_game_library", "msgid_app_library"];
  var SYNC_TAG = "[MaxHEN] folders sync ";
  var SYNC_INTERVAL = 500;
  var ICON_TABLE = "tbl_iconinfo";
  var CONCEPT_TABLE = "tbl_concepticoninfo";
  var HUB_BASE = "pslibraryhub:main?space=";
  var LAUNCH_URI = "psgm:play?id=";
  var STORE_HUB = "psgamehub:";
  var TITLE_ID = /^[A-Z]{4}[0-9]{5}$/;
  var TILE_ID = /^library-tile-(.*)-(col[0-9]+-row[0-9]+)$/;
  var LABEL_DIGITS = 9;
  var LABEL_ROOM = 36;
  var FOLDER_ID = /^NEXF([0-9]{5})$/;
  var LABEL_BOX = {
    position: "absolute",
    top: "100%",
    left: 0,
    right: 0,
    marginTop: 6,
    zIndex: 10,
    alignItems: "center"
  };
  var LABEL_TEXT = {
    color: "#ffffff",
    fontSize: 24,
    fontWeight: "bold",
    textAlign: "center"
  };
  var LABEL_PLATE = {
    backgroundColor: "rgba(16, 16, 16, 0.8)",
    borderRadius: 6,
    paddingHorizontal: 10
  };
  var HIDDEN_RAIL = {
    "create-playlist-grid-option": true,
    "add-more-to-playlist-grid-option": true
  };
  var HIDDEN_TABS = {
    "tab-bar-my-collection": true,
    "tab-bar-media-my-collection": true
  };
  var TAB_FALLBACK = {
    mycollection: "installed",
    mycollection_media: "installed_media"
  };
  var BLANK_LABEL = "msgid_sf_installed";
  var PLAY_LABELS = {"Play Game": true, Play: true, Start: true};
  var PLAY_KEYS = {msgid_play_game: true, msgid_play_game_cta: true};
  var TAB_LIST_NAME = "hubSDKtabList";
  var FOLDER_ROW = "NEXF";
  var VIEW_LIFE = 1000;
  var SEARCH_POLL = 500;
  var SEARCH_WAIT = 180000;
  var RENAME_REFRESH = 200;
  var WATCH_REPORT = 5000;

  function log(text) {
    if (NX)
      NX.log("folders library", text);
  }

  if (!NX)
    return;

  var trace = NX.tracer("folders library");
  var access = NX.access();

  if (!access.kind) {
    log("no module access, skipped");
    return;
  }

  var active = null;
  var accessorPatched = false;
  var conceptPatched = false;
  var providerPatched = false;
  var labelsPatched = false;
  var instance = g.__maxhenInstance || 0;
  var version = g.__maxhenFoldersVersion || 0;
  var listeners = [];
  var space = "game";
  var selectedTitleId = "";
  var optionsOpenFor = "";
  var optionsClosedAt = 0;
  var nativeApp = null;
  var searching = false;
  var typedSearch = "";
  var searchPoll = null;
  var searchTagged = null;
  var folders = readFolders(g.__maxhenFolders);
  var view = null;
  var userSort = typeof g.__maxhenFolderSort === "string" ? g.__maxhenFolderSort : "";
  var sortApplied = "";
  var listFields = null;
  var guessed = null;
  var refreshTimer = null;
  var reported = {};
  var textsSeen = 0;
  var tilesSeen = 0;
  var TEXT_LIMIT = 150;
  var TILE_LIMIT = 4;

  log("starting on " + access.kind + ", instance " + instance + ", version " +
      version + ", sort " + (userSort || "<none>") + ", running " +
      (g.__maxhenRunningTitle || "<none>") + ", title IDs " +
      (g.__maxhenTitleIds ? "on" : "off"));
  trace("folders", NX.summary(folders));

  function readFolders(saved) {
    var out = [];

    if (saved && typeof saved.length === "number")
      for (var f = 0; f < saved.length; f++)
        if (saved[f] && typeof saved[f].name === "string" && saved[f].titles &&
            typeof saved[f].titles.length === "number")
          out.push({name: saved[f].name, titles: saved[f].titles,
                    icon: typeof saved[f].icon === "string" ? saved[f].icon : ""});

    return out;
  }

  function once(what, text) {
    if (reported[what])
      return;

    reported[what] = true;
    log(text || what);
  }

  function describeRow(row) {
    var keys = [];

    if (!row || typeof row !== "object")
      return NX.show(row, 80);

    for (var key in row)
      if (keys.length < 16)
        keys.push(key);

    return "titleId " + row.titleId + ", keys " + keys.join(",");
  }

  function describeItems(res) {
    var items = res && res.items;

    if (!items || typeof items.length !== "number")
      return "no items list, result " + NX.show(res);

    return items.length + " item(s)" +
           (items.length ? ", first " + describeRow(items[0]) : "") +
           ", result keys " + NX.names(res).join(",");
  }

  function report(key, what, result, describe) {
    if (!result || typeof result.then !== "function") {
      trace(key, what + " returned " + NX.show(result) + ", not a promise");
      return;
    }

    result.then(function (value) {
      trace(key, what + " -> " + describe(value));
    }, function (e) {
      trace(key, what + " rejected: " + e);
    });
  }

  function selectionIsRunning(runningTitle) {
    if (!runningTitle)
      return false;

    if (selectedTitleId === runningTitle)
      return true;

    if (!/^NEXF[0-9]{5}$/.test(selectedTitleId))
      return false;

    var index = parseInt(selectedTitleId.substring(FOLDER_ROW.length), 10) - 1;
    var folder = folders[index];

    return !!folder && folder.titles.indexOf(runningTitle) !== -1;
  }

  function folderLink(titleId) {
    var match = FOLDER_ID.exec(titleId);
    var folder = match && folders[parseInt(match[1], 10) - 1];

    if (!folder)
      return "";

    return HUB_BASE + space + "&maxhenFolder=" +
           encodeURIComponent(folder.name) + "&maxhenTitles=" +
           folder.titles.join(",");
  }

  function relabeled(props, label) {
    var out = NX.copy(props);

    out.label = label;

    if (NX.has(props, "title"))
      out.title = label;

    if (NX.has(props, "titleForMenu"))
      out.titleForMenu = label;

    return out;
  }

  function folderButton(props) {
    if (!props || (props.testID !== "play-play-button" &&
                   props.id !== "play-play-button") ||
        !props.actionData || !props.actionData.params ||
        typeof props.actionData.params.url !== "string")
      return null;

    var titleId = props.actionData.params.url.replace(/^.*[?&]id=/, "")
                      .replace(/&.*$/, "");
    var link = folderLink(titleId);

    if (!link)
      return null;

    var out = relabeled(props, "Open");

    out.actionData = NX.copy(props.actionData);
    out.actionData.params = NX.copy(props.actionData.params);
    out.actionData.params.url = link;
    once("open|" + titleId,
         "play button for folder " + titleId + " now opens " + link);

    return out;
  }

  function decode(text) {
    try {
      return decodeURIComponent(text);
    } catch (e) {
      return text;
    }
  }

  function setActive(params, from) {
    trace("params|" + from, from + " query params " + NX.show(params, 900));

    if (params && typeof params.space === "string" && params.space)
      space = params.space;

    var titles = params && typeof params.maxhenTitles === "string"
                     ? params.maxhenTitles
                     : "";

    if (!titles) {
      if (active)
        log("folder cleared");

      active = null;
      return;
    }

    var name = typeof params.maxhenFolder === "string"
                   ? decode(params.maxhenFolder)
                   : "Folder";
    var key = name + "|" + titles;

    if (active && active.key === key)
      return;

    var wanted = {};
    var list = decode(titles).split(",");
    var count = 0;

    for (var i = 0; i < list.length; i++)
      if (/^[A-Z0-9]{9}$/.test(list[i]) && !wanted[list[i]]) {
        count++;
        wanted[list[i]] = count;
      }

    if (count !== list.length)
      log("ignored " + (list.length - count) + " of " + list.length +
          " id(s) in " + NX.show(titles, 300));

    active = {key: key, name: name, wanted: wanted};
    sortApplied = "";
    log("showing " + name + " (" + count + " title(s)) in " + space +
        ", from " + from);
    trace("wanted", name + " wants " + Object.keys(wanted).join(","));
  }

  function describeAccessor(A) {
    if (!A || (typeof A !== "object" && typeof A !== "function"))
      return NX.show(A, 80);

    return "getItems " + typeof A.getItems + "/" +
           (typeof A.getItems === "function" ? A.getItems.length : "-") +
           ", getTotalCount " + typeof A.getTotalCount + "/" +
           (typeof A.getTotalCount === "function" ? A.getTotalCount.length
                                                  : "-") +
           ", createAdapter " + typeof A.createAdapter +
           ", setEventListener " + typeof A.setEventListener + ", names " +
           NX.names(A).slice(0, 20).join(",");
  }

  function isAccessor(A, name, trusted) {
    if (!A || typeof A.getItems !== "function" ||
        typeof A.getTotalCount !== "function")
      return false;

    return trusted || (typeof A.createAdapter === "function" &&
                       String(A.createAdapter).indexOf(name) !== -1);
  }

  function trackListeners(A, table) {
    var setEventListener = A.setEventListener;

    if (typeof setEventListener !== "function")
      return false;

    A.setEventListener = function (ctx, listener) {
      for (var i = listeners.length - 1; i >= 0; i--)
        if (listeners[i].table === table && listeners[i].ctx === ctx)
          listeners.splice(i, 1);

      if (listener && typeof listener.handler === "function")
        listeners.push({ctx: ctx, listener: listener, table: table});

      trace("listener|" + table,
            "listener for " + table + " " +
                (listener && typeof listener.handler === "function"
                     ? "set"
                     : "cleared (" + NX.show(listener, 80) + ")") +
                ", context " + NX.show(ctx, 120) + ", " + listeners.length +
                " tracked");

      return setEventListener.apply(A, arguments);
    };

    return true;
  }

  function patchConcept(A, trusted) {
    if (A && A.nexhen)
      return true;

    if (!isAccessor(A, "ConceptBrowseItemAccessor", trusted)) {
      log("not the concept list: " + describeAccessor(A));
      return false;
    }

    var getItems = A.getItems;
    var getTotalCount = A.getTotalCount;

    log("concept list is " + describeAccessor(A));

    A.getTotalCount = function () {
      var raw = getTotalCount.apply(A, arguments);

      report("concept|count",
             "concept getTotalCount(" + NX.args(arguments) + ")", raw, NX.show);

      return raw;
    };

    A.getItems = function () {
      var raw = getItems.apply(A, arguments);

      report("concept|items", "concept getItems(" + NX.args(arguments) + ")",
             raw, describeItems);

      return raw;
    };

    A.nexhen = trackListeners(A, CONCEPT_TABLE);
    conceptPatched = conceptPatched || A.nexhen;

    return A.nexhen;
  }

  function patchAccessor(A, trusted) {
    if (A && A.nexhen)
      return true;

    if (!isAccessor(A, "AppBrowseItemAccessor", trusted)) {
      log("not the app list: " + describeAccessor(A));
      return false;
    }

    var getItems = A.getItems;
    var getTotalCount = A.getTotalCount;
    var setSearchCondition = A.setSearchCondition;

    log("app list is " + describeAccessor(A));

    if (!trackListeners(A, ICON_TABLE))
      log("app list has no setEventListener, refreshes will not reach it");

    function scan(ctx, fields, keep, stats) {
      var props = fields;

      if (props && typeof props.indexOf === "function" &&
          props.indexOf("titleId") === -1)
        props = props.concat(["titleId"]);

      var shape = String(props);
      var out = [];
      var total = 0;

      function page(offset, reading) {
        return reading.then(function (res) {
          var items = (res && res.items) || [];

          for (var i = 0; i < items.length; i++)
            if (items[i] && keep(items[i]))
              out.push(items[i]);

          trace("scan|page|" + shape,
                "scan page at " + offset + " of " + total + ", asked " +
                    PAGE + " -> " + describeItems(res) + ", " + out.length +
                    " kept so far");

          var next = offset + items.length;

          return items.length && next < total
                     ? page(next, getItems.call(A, ctx, props, next, PAGE))
                     : out;
        }, function (e) {
          trace("scan|page|" + shape,
                "scan page at " + offset + " of " + total + " rejected: " + e);

          throw e;
        });
      }

      var counting = getTotalCount.call(A, ctx);
      var first;

      try {
        first = getItems.call(A, ctx, props, 0, PAGE);
      } catch (e) {
        first = Promise.reject(e);
      }

      first.then(null, function () {});

      return counting.then(function (count) {
        total = (count && count.totalCount) || 0;

        if (stats)
          stats.total = total;

        trace("scan|count|" + shape,
              "scan of context " + NX.show(ctx, 120) + ": count result " +
                  NX.show(count) + ", reading " + total +
                  " row(s) with fields " + NX.show(props, 200));

        return total ? page(0, first) : out;
      }, function (e) {
        trace("scan|count|" + shape, "scan of context " + NX.show(ctx, 120) +
                                         ": count rejected: " + e);

        throw e;
      });
    }

    function folderRows(ctx, fields) {
      var wanted = active.wanted;
      var name = active.name;
      var stats = {total: 0, seen: 0, first: ""};

      return scan(ctx, fields, function (row) {
        stats.seen++;

        if (!stats.first)
          stats.first = describeRow(row);

        return wanted[row.titleId];
      }, stats).then(function (out) {
        trace("rows|" + name + "|" + String(fields),
              name + ": " + out.length + " of " + stats.seen +
                  " row(s) matched, list reports " + stats.total + ", wanted " +
                  Object.keys(wanted).join(",") + ", fields " +
                  NX.show(fields, 200) + ", first row " +
                  (stats.first || "none"));

        if (!userSort)
          out.sort(function (a, b) {
            return wanted[a.titleId] - wanted[b.titleId];
          });

        if (out.length) {
          var uris = [];

          for (var key in out[0])
            if (typeof out[0][key] === "string" &&
                out[0][key].indexOf(":") > 0 && out[0][key].length < 200)
              uris.push(key + "=" + out[0][key]);

          once("launch", "folder tiles open games directly; first row " +
                             uris.join(" | "));
        }

        for (var i = 0; i < out.length; i++)
          if (typeof out[i].titleId === "string" &&
              TITLE_ID.test(out[i].titleId) &&
              !FOLDER_ID.test(out[i].titleId) &&
              typeof out[i].deeplinkUri === "string" &&
              out[i].deeplinkUri.indexOf(STORE_HUB) === 0) {
            out[i] = NX.copy(out[i]);
            out[i].deeplinkUri = LAUNCH_URI + out[i].titleId;

            if (typeof out[i].hubAppUri === "string")
              out[i].hubAppUri = LAUNCH_URI + out[i].titleId;
          }

        return out;
      }, function (e) {
        trace("rows|" + name, name + ": reading the list failed: " + e);

        throw e;
      });
    }

    function folderRow(index, template) {
      var hub = HUB_BASE + space + "&maxhenFolder=" +
                encodeURIComponent(folders[index].name) + "&maxhenTitles=" +
                folders[index].titles.join(",");
      var row = NX.copy(template);
      var number = String(index + 1);

      while (number.length < 5)
        number = "0" + number;

      row.titleId = FOLDER_ROW + number;
      row.titleName = folders[index].name;
      row.deeplinkUri = hub;
      row.hubAppUri = hub;
      row.icon0PathWithTs = folders[index].icon;
      row.gameListInfo = null;
      row.entitlementInfo = null;

      return row;
    }

    function arrange(rows) {
      var owner = {};
      var members = [];
      var kept = [];
      var front = [];
      var i;

      for (i = 0; i < folders.length; i++) {
        members.push([]);

        for (var t = 0; t < folders[i].titles.length; t++)
          if (!NX.has(owner, folders[i].titles[t]))
            owner[folders[i].titles[t]] = i;
      }

      for (i = 0; i < rows.length; i++)
        if (NX.has(owner, rows[i].titleId))
          members[owner[rows[i].titleId]].push(rows[i]);
        else
          kept.push(rows[i]);

      var sizes = [];

      for (i = 0; i < folders.length; i++) {
        var count = members[i].length;
        var empty = !folders[i].titles.length && space === "game";
        var template = count ? members[i][0] : kept[0];

        sizes.push(folders[i].name + ":" + count);

        if ((count || empty) && template)
          front.push(folderRow(i, template));
      }

      trace("arrange|" + space,
            "main list in " + space + ": " + rows.length + " row(s) in, " +
                kept.length + " outside folders, " + front.length +
                " folder row(s) [" + sizes.join(", ") + "], first row " +
                (rows.length ? describeRow(rows[0]) : "none"));

      return front.concat(kept);
    }

    function arranging() {
      return !active && !searching && folders.length > 0;
    }

    function current(ctx, fields) {
      var mode = active ? "folder|" + active.key
                 : arranging() ? "main|" + version + "|" + space
                 : typedSearch ? "search|" + space : null;

      if (!mode) {
        trace("mode", "list left alone: no folder open, searching " +
                          searching + ", " + folders.length + " folder(s)");
        return null;
      }

      trace("mode", "list mode " + mode + ", sort " + (userSort || "<none>"));

      var key = mode + "|" + userSort + "|" + typedSearch + "|" + String(fields);

      if (view && view.ctx === ctx && view.key === key &&
          Date.now() - view.at < VIEW_LIFE)
        return view.rows;

      var all = scan(ctx, fields, function () {
        return true;
      });
      var rows = active ? folderRows(ctx, fields)
                 : arranging() ? all.then(arrange) : all;

      if (typedSearch)
        rows = rows.then(searchRows);

      view = {ctx: ctx, key: key, at: Date.now(), rows: rows};

      return rows;
    }

    A.getTotalCount = function (ctx) {
      var known = !!listFields;
      var rows = current(ctx, listFields || ["titleId"]);
      var what = "getTotalCount(" + NX.args(arguments) + ")" +
                 (known ? "" : " before the list's fields are known");

      if (!rows) {
        var raw = getTotalCount.apply(A, arguments);

        report("count|raw", what + " passed through", raw, NX.show);

        return raw;
      }

      var counted = Promise.all([getTotalCount.call(A, ctx), rows])
          .then(function (results) {
            var count = NX.copy(results[0] || {});

            count.totalCount = results[1].length + (active && active.bump || 0);

            if (!known)
              guessed = {ctx: ctx, rows: results[1].length};

            return count;
          });

      report("count|" + (active ? "folder" : "main"),
             what + (active ? " for the folder" : " for the main list"),
             counted, NX.show);

      return counted;
    };

    A.getItems = function (ctx, fields, offset, limit) {
      if (fields && typeof fields.length === "number")
        listFields = fields;

      var rows = current(ctx, fields);
      var what = "getItems(" + NX.args(arguments) + ")";

      if (!rows) {
        var raw = getItems.apply(A, arguments);

        report("items|raw", what + " passed through", raw, describeItems);

        return raw;
      }

      var start = offset || 0;
      var size = limit == null ? PAGE : limit;
      var sliced = rows.then(function (list) {
        if (guessed && guessed.ctx === ctx) {
          var counted = guessed.rows;

          guessed = null;

          if (counted !== list.length) {
            log("the count of " + counted +
                " was read before the list's fields were known, the list has " +
                list.length + " row(s), refreshing");
            schedule();
          }
        }

        return {ctxId: ctx, offset: start, items: list.slice(start, start + size)};
      });

      report("items|" + (active ? "folder" : "main"),
             what + (active ? " for the folder" : " for the main list"), sliced,
             describeItems);

      return sliced;
    };

    if (typeof setSearchCondition === "function")
      A.setSearchCondition = function (ctx) {
        var what = NX.args(arguments);

        if (view && view.ctx === ctx)
          view = null;

        trace("condition|" + what, "setSearchCondition(" + what + ")");

        return setSearchCondition.apply(A, arguments);
      };

    if (A.getItems === getItems || A.getTotalCount === getTotalCount)
      log("app list methods could not be replaced, the list stays stock");

    A.nexhen = true;
    accessorPatched = true;

    return true;
  }

  function sortKey(item) {
    var value = item && item.value;

    return value && typeof value.fieldName === "string"
               ? value.fieldName + "|" + value.direction
               : "";
  }

  function searchRows(rows) {
    var wanted = typedSearch.toLowerCase();
    var out = [];

    for (var i = 0; i < rows.length; i++)
      if (typeof rows[i].titleName === "string" &&
          rows[i].titleName.toLowerCase().indexOf(wanted) !== -1)
        out.push(rows[i]);

    trace("search|" + typedSearch + "|" + rows.length,
          "search \"" + typedSearch + "\": " + out.length + " of " +
              rows.length + " row(s)");

    return out;
  }

  function stopSearchPoll() {
    if (searchPoll && typeof g.clearInterval === "function")
      g.clearInterval(searchPoll);

    searchPoll = null;
  }

  g.__maxhenSearchDone = function (text, accepted) {
    stopSearchPoll();

    if (!accepted || typeof text !== "string")
      return;

    var next = text.replace(/^\s+|\s+$/g, "");

    if (next === typedSearch)
      return;

    typedSearch = next;
    log(typedSearch ? "searching for \"" + typedSearch + "\"" : "search cleared");
    view = null;
    schedule();
  };

  function openSearch() {
    if (!g.console || !g.console.log || typeof g.setInterval !== "function")
      return;

    var instance = g.__maxhenInstance || 0;
    var started = Date.now();

    stopSearchPoll();
    g.console.log("[MaxHEN] folders search " + instance + " " + typedSearch);
    searchPoll = g.setInterval(function () {
      if (Date.now() - started > SEARCH_WAIT) {
        stopSearchPoll();
        return;
      }

      g.console.log("[MaxHEN] folders search poll " + instance);
    }, SEARCH_POLL);
  }

  var searchParts = null;

  function searchButton(create) {
    if (!searchParts) {
      var buttons = NX.modules(function (ex) {
        return typeof ex.IconButton === "function";
      });
      var natives = NX.modules(isNative);

      if (!buttons.length || !natives.length)
        return null;

      searchParts = {Button: buttons[0].exports.IconButton,
                     View: natives[0].exports.View};
      log("search button built from modules " + buttons[0].id + " and " +
          natives[0].id);
    }

    return create(searchParts.View,
                  {key: "nexhen-search", style: {height: 72, width: 72}},
                  create(searchParts.Button, {
                    onPress: openSearch,
                    style: {height: "100%", width: "100%"},
                    iconId: "search",
                    testID: "nexhen-search-icon",
                    name: "nexhenSearchIcon",
                    accessibilitySpeakable: true,
                    accessibilityLabel: "Search",
                    legacy: false
                  }));
  }

  function withSearch(props, create) {
    if (access.kind !== "haul" || !NX.has(props, "sortFilter") ||
        typeof props.renderContentComponent !== "function")
      return null;

    var button = searchButton(create);

    if (!button)
      return null;

    var next = NX.copy(props);

    next.additionalOptions =
        Array.prototype.slice.call(props.additionalOptions || []).concat([button]);

    if (props.sortFilter && typeof props.sortFilter === "object") {
      var sort = props.sortFilter.selectedSort;

      if (!searchTagged || searchTagged.sort !== sort ||
          searchTagged.text !== typedSearch)
        searchTagged = {sort: sort, text: typedSearch,
                        copy: sort && typeof sort === "object" ? NX.copy(sort)
                                                               : sort};

      next.sortFilter = NX.copy(props.sortFilter);
      next.sortFilter.selectedSort = searchTagged.copy;
    }

    once("search", "search button added to the library");

    return next;
  }

  var HIDDEN_MENU = {MENU_ID_ADD_TO_PLAYLIST_MENU: true};

  function withoutGameLists(props) {
    var next = NX.withoutMenuItems(props, HIDDEN_MENU);

    if (next)
      once("gamelist", "removed Add to Game List from an options menu");

    return next;
  }

  function searchFirst(React, props, children) {
    if (access.kind !== "haul" || props.name !== "option-container" ||
        !React || typeof React.cloneElement !== "function")
      return null;

    var list = children.length === 1 && Array.isArray(children[0])
                   ? children[0]
                   : children;
    var at = -1;

    for (var i = 0; i < list.length; i++) {
      var inner = list[i] && list[i].props && list[i].props.children;

      if (inner && inner.key === "nexhen-search")
        at = i;
    }

    if (at <= 0)
      return null;

    var out = [React.cloneElement(list[at], {name: "first-option"})];

    for (var j = 0; j < list.length; j++)
      if (j !== at)
        out.push(j === 0 ? React.cloneElement(list[j], {name: ""}) : list[j]);

    once("search-first", "search button moved above sort");

    return out;
  }

  function untaggedHeader(props) {
    if (!active || !props.metadata || typeof props.title !== "string" ||
        !NX.has(props, "imageSrc"))
      return null;

    var next = NX.copy(props);

    next.metadata = null;
    once("header", "folder header drawn without a platform tag");

    return next;
  }

  var FOLDER_SORT = {
    label: "Folder Default",
    accessibilityLabel: "Folder Default",
    enabled: true,
    value: {fieldName: "maxhenFolder", direction: "folder"}
  };

  function isFolderSort(item) {
    return sortKey(item) === sortKey(FOLDER_SORT);
  }

  function withFolderSort(props, next) {
    if (!active)
      return next;

    var options = props.sortOptions;
    var listed = false;

    for (var i = 0; i < options.length; i++)
      if (isFolderSort(options[i]))
        listed = true;

    if (!listed) {
      next = next || NX.copy(props);
      next.sortOptions = [FOLDER_SORT].concat(Array.prototype.slice.call(options));
    }

    if (!userSort && !isFolderSort(props.selectedSort)) {
      next = next || NX.copy(props);
      next.selectedSort = FOLDER_SORT;
    }

    return next;
  }

  function sortMenu(props) {
    var change = props.onSortChange;

    if (change.nexhen) {
      applySort(props, change.original);

      return withFolderSort(props, null);
    }

    var next = NX.copy(props);

    next.onSortChange = function (item) {
      if (isFolderSort(item)) {
        userSort = "";
        sortApplied = "";
        view = null;

        if (g.console && g.console.log)
          g.console.log("[MaxHEN] folders sort ");

        schedule();

        return undefined;
      }

      var key = sortKey(item);

      if (key) {
        userSort = key;
        sortApplied = key;
        view = null;

        if (g.console && g.console.log)
          g.console.log("[MaxHEN] folders sort " + key);

        schedule();
      }

      return change.apply(this, arguments);
    };
    next.onSortChange.nexhen = true;
    next.onSortChange.original = change;

    applySort(props, change);

    return withFolderSort(props, next);
  }

  function applySort(props, change) {
    if (!active || !userSort || sortApplied === userSort ||
        typeof g.setTimeout !== "function")
      return;

    var options = props.sortOptions;
    var shown = sortKey(props.selectedSort);

    sortApplied = userSort;

    if (shown === userSort)
      return;

    for (var i = 0; i < options.length; i++)
      if (sortKey(options[i]) === userSort) {
        var option = options[i];

        g.setTimeout(function () {
          try {
            change(option);
          } catch (e) {
            log("restoring the sort failed: " + e);
          }
        }, 0);

        return;
      }
  }

  var textType = null;
  var textSearched = false;

  function isNative(exported) {
    return NX.has(exported, "Text") && NX.has(exported, "View") &&
           NX.has(exported, "StyleSheet");
  }

  function noteText(type) {
    if (!textType && type && type.displayName === "Text") {
      textType = type;
      log("title ID text taken from a text element");
    }
  }

  function nativeText() {
    if (textType || textSearched)
      return textType;

    textSearched = true;

    var found = NX.modules(isNative).concat(NX.modules(isNative, true));

    for (var i = 0; i < found.length && !textType; i++)
      if (found[i].exports.Text) {
        textType = found[i].exports.Text;
        log("title ID text taken from module " + found[i].id);
      }

    if (!textType)
      log("no text component among " + found.length +
          " module(s), waiting for a text element");

    return textType;
  }

  var rowTables = [];

  function spaceRows() {
    var room = g.__maxhenTitleIds ? LABEL_ROOM : 0;

    for (var i = 0; i < rowTables.length; i++) {
      var kept = rowTables[i];

      for (var columns in kept.stock)
        if (NX.has(kept.stock, columns))
          kept.table[columns].paddingVertical = kept.stock[columns] + room;
    }

    if (rowTables.length)
      once("rows|" + room, "grid rows spaced by " + room + " extra in " +
                               rowTables.length + " table(s)");
  }

  function watchRows(exports) {
    var table = exports.GridPadding;

    if (!table || typeof table !== "object")
      return false;

    for (var i = 0; i < rowTables.length; i++)
      if (rowTables[i].table === table)
        return true;

    var stock = {};

    for (var columns in table)
      if (NX.has(table, columns) && table[columns] &&
          typeof table[columns].paddingVertical === "number")
        stock[columns] = table[columns].paddingVertical;

    rowTables.push({table: table, stock: stock});
    spaceRows();

    return true;
  }

  var focusedTile = null;
  var focusWatchers = [];
  var focusHandlers = {};
  var focusLabel = null;

  function tileFocus(tile) {
    if (focusedTile === tile)
      return;

    focusedTile = tile;

    var watchers = focusWatchers.slice();

    for (var i = 0; i < watchers.length; i++)
      watchers[i]();
  }

  function focusHandler(tile, which, original) {
    var key = tile + "|" + which;
    var kept = focusHandlers[key];

    if (kept && kept.original === original)
      return kept.wrapped;

    var wrapped = function () {
      if (which === "onFocus")
        tileFocus(tile);
      else if (focusedTile === tile)
        tileFocus(null);

      return original.apply(this, arguments);
    };

    focusHandlers[key] = {original: original, wrapped: wrapped};

    return wrapped;
  }

  function watchedTile(React, tile, child) {
    if (!child || !child.props || typeof child.props.onFocus !== "function" ||
        typeof child.props.onBlur !== "function" ||
        typeof React.cloneElement !== "function")
      return null;

    return React.cloneElement(child, {
      onFocus: focusHandler(tile, "onFocus", child.props.onFocus),
      onBlur: focusHandler(tile, "onBlur", child.props.onBlur)
    });
  }

  function watchedTiles(React, tile, children) {
    var out = [];
    var watched = false;

    for (var i = 0; i < children.length; i++) {
      var next = watchedTile(React, tile, children[i]);

      watched = watched || !!next;
      out.push(next || children[i]);
    }

    if (!watched)
      once("no focus", "tile " + tile + " has no focus handlers, no title ID");

    return watched ? out : null;
  }

  function labelText(id) {
    var versions = g.__maxhenVersions;

    return versions && typeof versions[id] === "string"
               ? id + "  v" + versions[id] : id;
  }

  function focusLabelFor(React, make) {
    if (focusLabel)
      return focusLabel;

    focusLabel = function (props) {
      var state = React.useState(focusedTile === props.tile);
      var shown = state[0];
      var show = state[1];

      React.useEffect(function () {
        var watcher = function () {
          show(focusedTile === props.tile);
        };

        focusWatchers.push(watcher);
        watcher();

        return function () {
          var at = focusWatchers.indexOf(watcher);

          if (at !== -1)
            focusWatchers.splice(at, 1);
        };
      }, [props.tile]);

      if (!shown)
        return null;

      once("title ids", "title ID drawn under the focused tile, first " +
                            props.id);

      return make(props.View, {pointerEvents: "none", style: LABEL_BOX},
                  make(props.View, {style: LABEL_PLATE},
                       make(props.Text, {numberOfLines: 1, style: LABEL_TEXT},
                            labelText(props.id))));
    };

    return focusLabel;
  }

  function tileLabel(View, testID, React, make, children) {
    if (!g.__maxhenTitleIds || typeof make !== "function" || !React ||
        typeof React.useState !== "function")
      return null;

    var match = TILE_ID.exec(testID);

    if (!match)
      return null;

    var tiles = watchedTiles(React, match[2], children);
    var Text = tiles && match[1] && nativeText();

    if (!Text)
      return tiles;

    var id = match[1];
    var folder = FOLDER_ID.exec(id);

    if (folder) {
      id = String(parseInt(folder[1], 10));

      while (id.length < LABEL_DIGITS)
        id = "0" + id;
    }

    tiles.push(make(focusLabelFor(React, make),
                    {key: "nexhen-title-id", tile: match[2], id: id,
                     View: View, Text: Text}));

    return tiles;
  }

  var tabBarSeen = false;
  var tabBarOpacity = null;
  function tabListProp(props) {
    var keys = NX.names(props);

    for (var i = 0; i < keys.length; i++) {
      var value = props[keys[i]];

      if (typeof value !== "string")
        continue;

      if (value === TAB_LIST_NAME)
        return keys[i];

      if (value.toLowerCase().indexOf("tablist") !== -1)
        once("tab-list-seen|" + keys[i] + "=" + value,
             "tab list element " + keys[i] + "=" + value + ", props " +
                 keys.join(","));
    }

    return "";
  }

  function hiddenTabBar(props) {
    var next = NX.copy(props);
    var shown = props.tabListOpacity;

    next.tabListStyle = NX.copy(props.tabListStyle || {});
    next.tabListStyle.opacity = 0;
    next.tabListStyle.width = 0;
    next.tabListStyle.height = 0;
    next.tabListStyle.display = "none";

    if (shown && typeof shown === "object" &&
        typeof shown.setValue === "function" &&
        typeof shown.constructor === "function") {
      if (!tabBarOpacity)
        tabBarOpacity = new shown.constructor(0);

      next.tabListOpacity = tabBarOpacity;
    }

    if (!tabBarSeen) {
      tabBarSeen = true;
      log("tab bar element hidden, opacity value " +
          (tabBarOpacity ? "replaced" : NX.show(shown, 60)));
    }

    return next;
  }

  function hideTabs(React) {
    var create = React && React.createElement;

    if (typeof create !== "function" || create.nexhen)
      return;

    var wrapped = function (type, props) {
      noteText(type);

      if (props && props.testID === "tile-options-menu" &&
          typeof props.titleId === "string") {
        var menuTitle = props.titleId.replace(/_[0-9]+$/, "");

        if (TITLE_ID.test(menuTitle)) {
          selectedTitleId = menuTitle;
          once("menu|" + menuTitle, "options menu element for " + menuTitle);

          if (props.open) {
            optionsOpenFor = menuTitle;
            optionsClosedAt = 0;
          } else if (optionsOpenFor === menuTitle && !optionsClosedAt) {
            optionsClosedAt = Date.now();
          }

          if (props.open && typeof props.onClose === "function" &&
              !props.onClose.nexhen) {
            var onClose = props.onClose;
            var tracked = NX.copy(props);
            var menuCloseArgs = Array.prototype.slice.call(arguments);

            if (!onClose.nexhenClose) {
              onClose.nexhenClose = function () {
                if (optionsOpenFor && !optionsClosedAt)
                  optionsClosedAt = Date.now();

                return onClose.apply(this, arguments);
              };
              onClose.nexhenClose.nexhen = true;
            }

            tracked.onClose = onClose.nexhenClose;
            menuCloseArgs[1] = tracked;

            return create.apply(this, menuCloseArgs);
          }
        }
      }

      if (props && (props.testID === "play-play-button" ||
                    props.id === "play-play-button") &&
          props.actionData && props.actionData.params &&
          typeof props.actionData.params.url === "string") {
        var playTitle = props.actionData.params.url.replace(/^.*[?&]id=/, "")
                            .replace(/&.*$/, "");

        var opener = folderButton(props);

        if (opener) {
          var openArgs = Array.prototype.slice.call(arguments);

          openArgs[1] = opener;

          return create.apply(this, openArgs);
        }

        if (TITLE_ID.test(playTitle)) {
          selectedTitleId = playTitle;
          once("play|" + playTitle, "play button for " + playTitle);

          if (playTitle === g.__maxhenRunningTitle) {
            var label = g.__maxhenRunningMedia ? "Close Media" : "Close Game";
            var relabeledArgs = Array.prototype.slice.call(arguments);

            relabeledArgs[1] = relabeled(props, label);
            once("relabel|" + playTitle, "play button for " + playTitle +
                                             " now reads " + label);

            return create.apply(this, relabeledArgs);
          }
        }
      }

      if (props && typeof props.onSortChange === "function" &&
          props.sortOptions && typeof props.sortOptions.length === "number") {
        var menu = sortMenu(props);

        if (menu) {
          var menuArgs = Array.prototype.slice.call(arguments);

          menuArgs[1] = menu;

          return create.apply(this, menuArgs);
        }
      }

      if (props && typeof props.testID === "string" &&
          props.testID.indexOf("library-tile-") === 0) {
        var tileArgs = Array.prototype.slice.call(arguments);
        var labelled = tileLabel(type, props.testID, React, create,
                                 tileArgs.slice(2));

        if (labelled)
          return create.apply(this, tileArgs.slice(0, 2).concat(labelled));
      }

      if (props && access.kind === "haul" &&
          typeof props.onIconPress === "function" &&
          NX.has(props, "showTooltip") && props.showTooltip !== false) {
        var quietArgs = Array.prototype.slice.call(arguments);

        quietArgs[1] = NX.copy(props);
        quietArgs[1].showTooltip = false;

        return create.apply(this, quietArgs);
      }

      var reordered = props && searchFirst(
          React, props, Array.prototype.slice.call(arguments, 2));

      if (reordered)
        return create.apply(this, [type, props].concat(reordered));

      var searchable = props && withSearch(props, create);

      if (searchable) {
        var searchArgs = Array.prototype.slice.call(arguments);

        searchArgs[1] = searchable;

        return create.apply(this, searchArgs);
      }

      var header = props && untaggedHeader(props);

      if (header) {
        var headerArgs = Array.prototype.slice.call(arguments);

        headerArgs[1] = header;

        return create.apply(this, headerArgs);
      }

      if (props && props.testID === "hubsdk-TabViewPS") {
        var args = Array.prototype.slice.call(arguments);
        args[1] = hiddenTabBar(props);

        return create.apply(this, args);
      }

      return create.apply(this, arguments);
    };

    wrapped.nexhen = true;

    try {
      React.createElement = wrapped;

      if (React.default && React.default.createElement === create)
        React.default.createElement = wrapped;

      log("tab bar hidden: " + (React.createElement === wrapped));
    } catch (e) {
      log("hiding the tab bar failed: " + e);
    }
  }

  function patchProvider(Context) {
    var React = NX.react([HAUL_REACT]);

    if (Context && Context.nexhen)
      return true;

    if (!Context || !React || !Context.Provider) {
      log("hub context not usable: context " + typeof Context + ", React " +
          typeof React + ", Provider " + typeof (Context && Context.Provider));
      return false;
    }

    var Real = Context.Provider;

    Context.Provider = function (props) {
      try {
        setActive(props && props.value && props.value.queryParams, "provider");
      } catch (e) {
        log("reading hub params failed: " + e);
      }

      return React.createElement(Real, props);
    };

    if (Context.Provider === Real)
      log("hub context Provider could not be replaced");

    Context.nexhen = true;
    providerPatched = true;
    hideTabs(React);

    return true;
  }

  function patchLabels(I18n) {
    if (I18n && I18n.t && I18n.t.nexhen)
      return true;

    if (!I18n || typeof I18n.t !== "function") {
      log("labels not usable: I18nPS " + typeof I18n + ", t " +
          typeof (I18n && I18n.t));
      return false;
    }

    var translate = I18n.t;
    var wrapped = function (key, args) {
      if (key === BLANK_LABEL)
        return String.fromCharCode(160);

      var text = translate.apply(this, arguments);

      if (active && textsSeen < TEXT_LIMIT && !reported["text|" + key]) {
        textsSeen++;
        once("text|" + key,
             "text asked in a folder: " + key + " = " + NX.show(text, 60));
      }

      if ((PLAY_LABELS[text] || PLAY_KEYS[key]) &&
          (space === "game" || space === "media")) {
        if (selectionIsRunning(g.__maxhenRunningTitle))
          return g.__maxhenRunningMedia ? "Close Media" : "Close Game";
      }

      if (active && TITLE_LABELS.indexOf(key) !== -1)
        return active.name;

      if (!active || LABELS.indexOf(key) === -1)
        return text;

      return active.name;
    };

    wrapped.nexhen = true;
    I18n.t = wrapped;
    labelsPatched = true;

    if (I18n.t !== wrapped)
      log("labels could not be replaced");

    return true;
  }

  function guarded(what, work) {
    return function (exports, id) {
      try {
        var done = work(exports, id);

        log(what + " " + (done ? "patched" : "not patched") + " in module " + id);
      } catch (e) {
        log("patching " + what + " failed in module " + id + ": " + e);
      }
    };
  }

  function closeRunningPlay(meta) {
    var running = g.__maxhenRunningTitle;

    if (!running || !meta || !meta.buttons || typeof meta.buttons.length !== "number")
      return meta;

    var changed = false;
    var buttons = [];

    for (var i = 0; i < meta.buttons.length; i++) {
      var button = meta.buttons[i];
      var url = button && button.action && button.action.params &&
                        typeof button.action.params.url === "string"
                    ? button.action.params.url
                    : "";

      if (url === "psgm:play?id=" + running) {
        var closing = NX.copy(button);

        closing.action = NX.copy(button.action);
        closing.action.params = NX.copy(button.action.params);
        closing.action.params.url = url + "&nexhenClose=1";
        button = closing;
        changed = true;
      }

      buttons.push(button);
    }

    if (!changed)
      return meta;

    var out = NX.copy(meta);

    out.buttons = buttons;
    once("close|" + running, "play button for " + running + " now closes it");

    return out;
  }

  NX.watch("getPlayMetadata", guarded("play metadata", function (exports) {
    var original = exports.getPlayMetadata;

    if (typeof original !== "function")
      return false;

    if (original.nexhen)
      return true;

    var wrapped = function () {
      var result = original.apply(this, arguments);

      return Promise.resolve(result).then(function (meta) {
        try {
          return closeRunningPlay(meta);
        } catch (e) {
          log("play metadata failed: " + e);

          return meta;
        }
      });
    };

    wrapped.nexhen = true;

    Object.defineProperty(exports, "getPlayMetadata", {
      configurable: true,
      enumerable: true,
      get: function () {
        return wrapped;
      }
    });

    return exports.getPlayMetadata === wrapped;
  }));

  NX.watch("NativeApp", guarded("native app", function (exports) {
    var native = exports.NativeApp;

    if (!native || typeof native.killApp !== "function")
      return false;

    nativeApp = native;

    return true;
  }));

  NX.watch("LinkingPS", guarded("linking", function (exports) {
    var linking = exports.LinkingPS;

    if (!linking || typeof linking.openURL !== "function")
      return false;

    if (linking.openURL.nexhen)
      return true;

    var open = linking.openURL;
    var wrapped = function (url) {
      var closing = typeof url === "string" &&
                    (url.indexOf("nexhenClose=1") !== -1 ||
                     (g.__maxhenRunningTitle &&
                      optionsOpenFor === g.__maxhenRunningTitle &&
                      (!optionsClosedAt || Date.now() - optionsClosedAt < 1500) &&
                      url === LAUNCH_URI + g.__maxhenRunningTitle));

      if (closing) {
        once("closing|" + url, "closing the running game from " + url);

        if (nativeApp && g.__maxhenRunningTitle) {
          try {
            return Promise.resolve(nativeApp.killApp(g.__maxhenRunningTitle));
          } catch (e) {
            log("killApp failed: " + e);
          }
        }

        if (g.console && g.console.log)
          g.console.log("[MaxHEN] folders close game");

        return Promise.resolve(true);
      }

      return open.apply(this, arguments);
    };

    wrapped.nexhen = true;
    linking.openURL = wrapped;

    return linking.openURL === wrapped;
  }));

  NX.watch("AppBrowseItemAccessor", guarded("accessor", function (exports) {
    return patchAccessor(exports.AppBrowseItemAccessor, true);
  }));

  NX.watch("ConceptBrowseItemAccessor", guarded("concept list", function (exports) {
    return patchConcept(exports.ConceptBrowseItemAccessor, true);
  }));

  NX.watch("HubAppContext", guarded("hub context", function (exports) {
    return patchProvider(exports.HubAppContext);
  }));

  NX.watch("I18nPS", guarded("labels", function (exports) {
    return patchLabels(exports.I18nPS);
  }));

  NX.watch("GridPadding", guarded("grid rows", watchRows));

  NX.watch("getSortFilterHeader", guarded("sort header", function (exports) {
    var original = exports.getSortFilterHeader;

    if (typeof original !== "function")
      return false;

    if (original.nexhen)
      return true;

    var wrapped = function () {
      var args = Array.prototype.slice.call(arguments);

      if (active && !userSort)
        args[0] = FOLDER_SORT;

      var text = original.apply(this, args);

      if (!typedSearch)
        return text;

      var found = "Search: \"" + typedSearch + "\"";

      return text ? text + " | " + found : found;
    };

    wrapped.nexhen = true;

    Object.defineProperty(exports, "getSortFilterHeader", {
      configurable: true,
      enumerable: true,
      get: function () {
        return wrapped;
      }
    });

    return exports.getSortFilterHeader === wrapped;
  }));

  NX.watch("useTileOptionsMenu", guarded("tile options", function (exports) {
    var original = exports && exports.useTileOptionsMenu;

    if (original && original.nexhen)
      return true;

    if (typeof original !== "function")
      return false;

    var wrapped = function (options) {
      var result = original.apply(this, arguments);

      if (!result || typeof result.onOptionsKeyDown !== "function" ||
          !options || typeof options.titleId !== "string" ||
          (!TITLE_ID.test(options.titleId) &&
           !/^NEXF[0-9]{5}$/.test(options.titleId)))
        return result;

      var out = NX.copy(result);
      var press = result.onOptionsKeyDown;

      out.onOptionsKeyDown = function () {
        selectedTitleId = options.titleId;
        once("options-title|" + selectedTitleId,
             "Options opened for " + selectedTitleId);

        return press.apply(this, arguments);
      };

      return out;
    };

    wrapped.nexhen = true;
    exports.useTileOptionsMenu = wrapped;

    if (exports.useTileOptionsMenu !== wrapped)
      log("tile options export could not be replaced");

    return true;
  }));

  if (access.kind === "haul") {
    var load = access.haul.l;

    var applyHaul = function () {
      var entry = access.cache[ACCESSOR_MODULE];
      var concept = access.cache[CONCEPT_MODULE];

      if (!accessorPatched && entry && entry.l)
        guarded("accessor", function (exports) {
          return patchAccessor(exports, false);
        })(entry.exports, ACCESSOR_MODULE);

      if (!conceptPatched && concept && concept.l)
        guarded("concept list", function (exports) {
          return patchConcept(exports, false);
        })(concept.exports, CONCEPT_MODULE);
    };

    access.haul.l = function (id) {
      var result = load.apply(this, arguments);

      if (id === ACCESSOR_MODULE || id === CONCEPT_MODULE)
        applyHaul();

      return result;
    };

    applyHaul();

    try {
      access.require(HUB_CONTEXT_MODULE);
    } catch (e) {
      log("loading hub context module " + HUB_CONTEXT_MODULE + " failed: " + e);
    }
  }

  if (!labelsPatched)
    try {
      var holder = NX.dllExport("I18nPS");
      var ps = holder ? holder : (typeof g.base_dll === "function"
                                      ? g.base_dll(HAUL_REACT_NATIVE_PS)
                                      : null);

      patchLabels(ps && ps.I18nPS);
    } catch (e) {
      log("patching labels failed: " + e);
    }

  var chain = 0;

  function runningChanged(title) {
    log("running title now " + (title || "<none>") + ", folder " + !!active);

    if (!active || typeof g.setTimeout !== "function") {
      refresh();

      return;
    }

    var shown = active;

    shown.bump = 1;
    refresh();

    g.setTimeout(function () {
      shown.bump = 0;
      refresh();
    }, RENAME_REFRESH);
  }

  (function () {
    var current = g.__maxhenRunningTitle;

    try {
      Object.defineProperty(g, "__maxhenRunningTitle", {
        configurable: true,
        get: function () {
          return current;
        },
        set: function (value) {
          var changed = value !== current;

          current = value;

          if (changed)
            runningChanged(value);
        }
      });
    } catch (e) {
      log("running watch failed: " + e);
    }
  })();

  (function () {
    var shown = !!g.__maxhenTitleIds;

    try {
      Object.defineProperty(g, "__maxhenTitleIds", {
        configurable: true,
        get: function () {
          return shown;
        },
        set: function (value) {
          var changed = !!value !== shown;

          shown = !!value;

          if (changed) {
            log("title IDs on tiles " + (shown ? "on" : "off"));
            spaceRows();
            schedule();
          }
        }
      });
    } catch (e) {
      log("title ID watch failed: " + e);
    }
  })();

  function refresh() {
    view = null;
    trace("refresh", "refreshing " + listeners.length + " list(s), folder " +
                         (active ? active.name : "<none>"));

    for (var j = 0; j < listeners.length; j++) {
      try {
        listeners[j].listener.handler({TableName: listeners[j].table});
      } catch (e) {
        log("list refresh failed: " + e);
      }
    }
  }

  function schedule() {
    if (refreshTimer || typeof g.setTimeout !== "function")
      return;

    refreshTimer = g.setTimeout(function () {
      refreshTimer = null;
      refresh();
    }, 0);
  }

  function noteSearch(text) {
    var now = typeof text === "string" && text.length > 0;

    if (now === searching)
      return;

    searching = now;
    log("search " + (now ? "started" : "ended"));
    schedule();
  }

  function dropped(what, parents) {
    once("drop " + what, "removed " + what);
    chain = parents;

    return NX.DROP;
  }

  function isTab(entry) {
    return !!entry && typeof entry === "object" &&
           typeof entry.testID === "string" &&
           entry.testID.indexOf("tab-bar-") === 0;
  }

  function trimTabs(list) {
    var out = [];

    for (var i = 0; i < list.length; i++)
      if (!(isTab(list[i]) && HIDDEN_TABS[list[i].testID]))
        out.push(list[i]);

    return out;
  }

  function launchable(data) {
    if (!data || typeof data !== "object" ||
        typeof data.tileDeeplinkUri !== "string" ||
        data.tileDeeplinkUri.indexOf(STORE_HUB) !== 0 ||
        typeof data.titleId !== "string" || !TITLE_ID.test(data.titleId) ||
        FOLDER_ID.test(data.titleId) ||
        data.isInMediaSpace || data.isInstalled === false ||
        data.isExtHDDDisconnectedTitle || data.numTitles > 1)
      return data;

    var out = NX.copy(data);

    out.tileDeeplinkUri = LAUNCH_URI + data.titleId;
    once("launch", "tiles open the title directly");

    return out;
  }

  function libraryElement(type, props) {
    noteText(type);

    var value = props.value;

    if (value && typeof value === "object" && value.queryParams &&
        NX.has(value, "isHubFocused"))
      setActive(value.queryParams, "element");

    if (typeof props.iconTestID === "string" && HIDDEN_RAIL[props.iconTestID])
      return dropped(props.iconTestID, 1);

    if (chain > 0 && props.children === null) {
      chain--;

      return NX.DROP;
    }

    chain = 0;

    var next = null;

    if (NX.has(props, "searchText"))
      noteSearch(props.searchText);

    if (typeof props.defaultTab === "string" && TAB_FALLBACK[props.defaultTab]) {
      next = NX.copy(props);
      next.defaultTab = TAB_FALLBACK[props.defaultTab];
    }

    if (props.testID === "hubsdk-TabViewPS")
      next = hiddenTabBar(next || props);

    var tabListKey = props.testID === "hubsdk-TabViewPS" ? "" : tabListProp(props);

    if (tabListKey && props.focusable !== false) {
      next = NX.copy(next || props);
      next.focusable = false;
      once("tab-list-focus|" + tabListKey,
           "tab list made unfocusable through " + tabListKey + ", props " +
               NX.names(props).join(","));
    }

    next = untaggedHeader(next || props) || next;
    next = withoutGameLists(next || props) || next;
    next = folderButton(next || props) || next;

    if (typeof props.onSortChange === "function" && props.sortOptions &&
        typeof props.sortOptions.length === "number") {
      var menu = sortMenu(next || props);

      if (menu)
        next = menu;
    }

    if (typeof props.testID === "string" &&
        props.testID.indexOf("library-tile-") === 0) {
      var React = NX.react([HAUL_REACT]);
      var labelled = tileLabel(
          type, props.testID, React, React && React.createElement,
          [].concat(props.children === undefined ? [] : props.children));

      if (labelled) {
        next = next || NX.copy(props);
        next.children = labelled;
      }
    }

    var appData = props.appBrowseData;
    var conceptData = props.conceptBrowseData;

    if ((appData || conceptData) && tilesSeen < TILE_LIMIT) {
      tilesSeen++;
      log("tile data " + tilesSeen + ": app " + NX.show(appData, 240) +
          ", concept " + NX.show(conceptData, 240));
    }

    var app = launchable(appData);
    var concept = launchable(conceptData);

    if (app !== props.appBrowseData || concept !== props.conceptBrowseData) {
      next = next || NX.copy(props);

      if (app !== props.appBrowseData)
        next.appBrowseData = app;

      if (concept !== props.conceptBrowseData)
        next.conceptBrowseData = concept;
    }

    for (var k in props) {
      var item = props[k];

      if (!item || typeof item !== "object")
        continue;

      var tabs = Array.isArray(item) ? item : item.tabs;

      if (Array.isArray(tabs) && tabs.length && isTab(tabs[0])) {
        var trimmed = trimTabs(tabs);

        if (trimmed.length === tabs.length)
          continue;

        next = next || NX.copy(props);

        if (Array.isArray(item)) {
          next[k] = trimmed;
        } else {
          next[k] = NX.copy(item);
          next[k].tabs = trimmed;
        }

        once("tabs", "removed the Your Collection tab");
      } else if (item.isSearchDisabled === true &&
                 typeof item.openOSKLocationSceneName === "string" &&
                 item.openOSKLocationSceneName.indexOf(":installed") !== -1) {
        item.isSearchDisabled = false;
        once("search", "search enabled for installed");
      }
    }

    return next;
  }

  if (access.kind === "webpack")
    NX.elements(libraryElement);

  function findFolder(saved, current) {
    var best = null;
    var score = 0;

    if (!saved || typeof saved.length !== "number")
      return null;

    for (var i = 0; i < saved.length; i++) {
      var folder = saved[i];

      if (!folder || !folder.titles || typeof folder.titles.length !== "number")
        continue;

      if (folder.name === current.name)
        return folder;

      var shared = 0;

      for (var t = 0; t < folder.titles.length; t++)
        if (current.wanted[folder.titles[t]])
          shared++;

      if (shared > score) {
        score = shared;
        best = folder;
      }
    }

    return best;
  }

  g.__maxhenFoldersSync = function (saved, next) {
    version = next;
    folders = readFolders(saved);
    view = null;
    trace("sync", "sync to version " + next + ": " + NX.summary(folders));

    if (!active) {
      refresh();
      log("synced version " + next + ", " + folders.length + " folder(s)");

      return;
    }

    var folder = findFolder(saved, active);
    var titles = folder ? folder.titles : [];
    var wanted = {};
    var renamed = !!folder && folder.name !== active.name;

    for (var i = 0; i < titles.length; i++)
      if (!wanted[titles[i]])
        wanted[titles[i]] = i + 1;

    active.wanted = wanted;

    if (folder)
      active.name = folder.name;

    if (renamed && typeof g.setTimeout === "function") {
      var shown = active;

      shown.bump = 1;
      refresh();

      g.setTimeout(function () {
        shown.bump = 0;
        refresh();
      }, RENAME_REFRESH);
    } else {
      refresh();
    }

    log("synced version " + next + ", " + active.name + " has " +
        titles.length + " title(s), " + listeners.length + " list(s) refreshed");
  };

  if (instance && typeof g.setInterval === "function")
    g.setInterval(function () {
      if (g.console && g.console.log)
        g.console.log(SYNC_TAG + instance + " " + version);
    }, SYNC_INTERVAL);

  log("ready on " + access.kind + ", provider " +
      (providerPatched ? "patched" : "not patched") + ", accessor " +
      (accessorPatched ? "patched" : "waiting") + ", concept list " +
      (conceptPatched ? "tracked" : "waiting") + ", labels " +
      (labelsPatched ? "patched" : "unchanged"));
  trace("watching", "watching at start: " + NX.watching());

  if (typeof g.setTimeout === "function")
    g.setTimeout(function () {
      trace("watching", "watching after " + WATCH_REPORT + " ms: " +
                            NX.watching() + "; accessor " + accessorPatched +
                            ", concept " + conceptPatched + ", provider " +
                            providerPatched + ", labels " + labelsPatched +
                            ", " + listeners.length + " listener(s)");
    }, WATCH_REPORT);
})(typeof globalThis !== "undefined" ? globalThis : this);
)MAXJS";

constexpr char kHomeUiTitleId[] = "NPXS40002";
constexpr char kLibraryTitleId[] = "NPXS40071";
constexpr char kExecutorNamespace[] = "ReactNative.JavaScriptCore.Executor";
constexpr char kLogTag[] = "[MaxHEN]";
constexpr char kFoldersReady[] = "[MaxHEN] folders tile list patched";
constexpr char kFolderOptions[] = "[MaxHEN] folders options ";
constexpr char kFoldersSync[] = "[MaxHEN] folders sync ";
constexpr char kFoldersSort[] = "[MaxHEN] folders sort ";
constexpr char kFoldersSpaces[] = "[MaxHEN] folders spaces ";
constexpr char kFoldersClose[] = "[MaxHEN] folders close game";
constexpr char kSearchPoll[] = "[MaxHEN] folders search poll ";
constexpr char kSearchOpen[] = "[MaxHEN] folders search ";
constexpr size_t kMaxReport = 600;
constexpr size_t kMaxLibraryApps = 4;
constexpr char kHandleFile[] = "/user/data/MaxHEN/tmp/shellui_gchandles.txt";

void (*RunScript_orig)(MonoObject *executor, MonoObject *bundle) = nullptr;
void (*ConsoleLog_orig)(MonoString *message, int level, void *error,
                        void *userarg) = nullptr;

std::atomic<bool> folders_active{false};
std::mutex sort_lock;
std::string folder_sort;

struct MonoRoot {
  uint32_t handle = 0;
  MonoObject *obj = nullptr;
  explicit MonoRoot(MonoObject *o) : obj(o) {
    if (obj && mono_gchandle_new)
      handle = mono_gchandle_new(obj, 0);
  }
  ~MonoRoot() {
    if (handle && mono_gchandle_free)
      mono_gchandle_free(handle);
  }
  MonoObject *get() const { return obj; }
};

MonoObject *handle_target(uint32_t handle) {
  return (handle && mono_gchandle_get_target)
             ? mono_gchandle_get_target(handle)
             : nullptr;
}

std::string sort_global() {
  std::lock_guard<std::mutex> guard(sort_lock);
  return std::string(kScriptGlobal) + ".__maxhenFolderSort = \"" + folder_sort +
         "\";\n";
}

void remember_sort(const std::string &key) {
  if (key.size() > 64)
    return;
  for (char c : key)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '|')
      return;
  std::lock_guard<std::mutex> guard(sort_lock);
  folder_sort = key;
}

struct ScriptApp {
  unsigned instance;
  uint32_t executor;
  bool home;
};

std::mutex apps_lock;
std::vector<ScriptApp> script_apps;
unsigned last_instance = 0;
std::atomic<bool> apps_adopted{false};
std::atomic<bool> hub_ready{false};

constexpr char kHubReady[] = "[MaxHEN] hub ready";
constexpr char kHubPoll[] = "[MaxHEN] hub poll";

constexpr char kHubJs[] = R"MAXHUB(
(function (g) {
  try {
    var NX = g.__maxhen;
    if (!NX) return;
    var React = NX.react && NX.react();
    var access = NX.access && NX.access();
    if (!React || !access || !access.kind) return;

    var View = null, Text = null;
    try {
      var mods = NX.find ? NX.find(function (m) {
        return m && typeof m === "object" && m.View && m.Text;
      }) : null;
      if (mods && mods.length) {
        View = mods[0].View;
        Text = mods[0].Text;
      }
    } catch (e) {}
    if (!View || !Text) return;

    var state = {
      open: false,
      data: {
        ver: "MaxHEN",
        fw: "PS5",
        ip: "Offline",
        cpu: 0,
        soc: 0,
        fan: 0,
        ram: "--",
        pt: "--",
        svcs: ""
      }
    };
    var setHubState = null;
    var pollTimer = null;
    var autoCloseTimer = null;

    function say(msg) {
      try {
        if (g.console && g.console.log) g.console.log("[MaxHEN] " + msg);
      } catch (e) {}
    }

    function stopTimers() {
      if (pollTimer) { g.clearInterval(pollTimer); pollTimer = null; }
      if (autoCloseTimer) { g.clearTimeout(autoCloseTimer); autoCloseTimer = null; }
    }

    function pushRender() {
      if (typeof setHubState === "function") {
        setHubState({ open: state.open, data: Object.assign({}, state.data) });
      }
    }

    var HubOverlay = React.memo(function MaxHenHubOverlay() {
      var pair = React.useState({ open: state.open, data: state.data });
      var cur = pair[0];
      setHubState = pair[1];
      if (!cur.open) return null;
      var d = cur.data || {};
      return React.createElement(
        View,
        {
          pointerEvents: "none",
          style: {
            position: "absolute",
            left: 110,
            right: 110,
            top: 90,
            backgroundColor: "rgba(10, 13, 18, 0.94)",
            borderRadius: 18,
            borderWidth: 1.5,
            borderColor: "rgba(245, 183, 79, 0.55)",
            paddingHorizontal: 32,
            paddingVertical: 24
          }
        },
        React.createElement(
          View,
          { style: { flexDirection: "row", justifyContent: "space-between", alignItems: "center", marginBottom: 18 } },
          React.createElement(
            Text,
            { style: { color: "#F8FAFC", fontSize: 30, fontWeight: "700" } },
            "MaxHEN Hub  " + (d.ver || "")
          ),
          React.createElement(
            Text,
            { style: { color: "#FFD584", fontSize: 20, fontWeight: "600" } },
            (d.fw || "PS5") + "   http://" + (d.ip || "Offline") + ":9080"
          )
        ),
        React.createElement(
          View,
          { style: { flexDirection: "row", justifyContent: "space-between" } },
          React.createElement(
            View,
            { style: { flex: 1, backgroundColor: "rgba(18, 23, 34, 0.92)", borderRadius: 12, padding: 16, marginRight: 14, borderWidth: 1, borderColor: "rgba(255,255,255,0.12)" } },
            React.createElement(Text, { style: { color: "#94A3B8", fontSize: 16 } }, "Thermal"),
            React.createElement(Text, { style: { color: "#34D399", fontSize: 24, fontWeight: "700", marginTop: 6 } }, "CPU " + (d.cpu || 0) + "°C   SoC " + (d.soc || 0) + "°C")
          ),
          React.createElement(
            View,
            { style: { flex: 1, backgroundColor: "rgba(18, 23, 34, 0.92)", borderRadius: 12, padding: 16, marginRight: 14, borderWidth: 1, borderColor: "rgba(255,255,255,0.12)" } },
            React.createElement(Text, { style: { color: "#94A3B8", fontSize: 16 } }, "Cooling"),
            React.createElement(Text, { style: { color: "#F8FAFC", fontSize: 24, fontWeight: "700", marginTop: 6 } }, "Fan " + (d.fan || 0) + "%")
          ),
          React.createElement(
            View,
            { style: { flex: 1, backgroundColor: "rgba(18, 23, 34, 0.92)", borderRadius: 12, padding: 16, borderWidth: 1, borderColor: "rgba(255,255,255,0.12)" } },
            React.createElement(Text, { style: { color: "#94A3B8", fontSize: 16 } }, "Memory & Page Table"),
            React.createElement(Text, { style: { color: "#F5B74F", fontSize: 22, fontWeight: "700", marginTop: 6 } }, (d.ram || "--") + "   PT " + (d.pt || "--"))
          )
        ),
        React.createElement(
          View,
          { style: { flexDirection: "row", justifyContent: "space-between", alignItems: "center", marginTop: 18 } },
          React.createElement(Text, { style: { color: "#94A3B8", fontSize: 17 } }, "Active Services: " + (d.svcs || "None")),
          React.createElement(Text, { style: { color: "#64748B", fontSize: 16 } }, "Hold L1 + R1 + Options for In-Game Quick Deck")
        )
      );
    });

    if (NX.elements) {
      var mounted = false;
      NX.elements(function (type, props, children) {
        if (!mounted && type === View && props && props.style && !props.pointerEvents) {
          mounted = true;
          var arr = Array.isArray(children) ? children.slice() : (children ? [children] : []);
          arr.push(React.createElement(HubOverlay, { key: "__maxhen_hub_overlay" }));
          return arr;
        }
        return undefined;
      });
    }

    g.__maxhenHub = {
      open: function (data) {
        if (data) state.data = data;
        state.open = true;
        pushRender();
        stopTimers();
        pollTimer = g.setInterval(function () { say("hub poll"); }, 1000);
        autoCloseTimer = g.setTimeout(function () { g.__maxhenHub.close(); }, 12000);
      },
      close: function () {
        state.open = false;
        stopTimers();
        pushRender();
      },
      update: function (data) {
        if (data) state.data = data;
        if (state.open) pushRender();
      }
    };
    say("hub ready");
  } catch (e) {}
})(typeof globalThis !== "undefined" ? globalThis : this);
)MAXHUB";

void save_handles() {
  FILE *file = std::fopen(kHandleFile, "w");
  if (!file)
    return;
  std::fprintf(file, "%d %s\n", static_cast<int>(getpid()), MAXHEN_VERSION);
  for (const ScriptApp &app : script_apps)
    std::fprintf(file, "%u %u %d\n", app.instance, app.executor,
                 app.home ? 1 : 0);
  std::fclose(file);
}

void adopt_or_release_apps() {
  FILE *file = std::fopen(kHandleFile, "r");
  if (!file)
    return;
  int pid = 0;
  char revision[64] = {};
  std::vector<ScriptApp> found;
  if (std::fscanf(file, "%d %63s", &pid, revision) == 2 &&
      pid == static_cast<int>(getpid())) {
    unsigned instance = 0, handle = 0;
    int home = 0;
    while (std::fscanf(file, "%u %u %d", &instance, &handle, &home) == 3)
      found.push_back({instance, handle, home != 0});
  }
  std::fclose(file);

  bool has_home = false;
  for (const ScriptApp &app : found)
    has_home = has_home || app.home;

  if (has_home && std::strcmp(revision, MAXHEN_VERSION) == 0) {
    std::lock_guard<std::mutex> guard(apps_lock);
    script_apps = found;
    for (const ScriptApp &app : found)
      last_instance = std::max(last_instance, app.instance);
    apps_adopted.store(true, std::memory_order_release);
    LOG_INFO("[Folders] Adopted %zu running app(s) from earlier load",
             found.size());
    return;
  }

  if (mono_gchandle_free) {
    for (const ScriptApp &app : found)
      mono_gchandle_free(app.executor);
  }
  (void)std::remove(kHandleFile);
}

std::string string_property(MonoObject *instance, const char *name) {
  return instance ? GetPropertyValue(instance, name) : std::string();
}

MonoMethod *find_method_in_hierarchy(MonoClass *klass, const char *name,
                                     int params) {
  while (klass) {
    MonoMethod *m = mono_class_get_method_from_name(klass, name, params);
    if (m)
      return m;
    klass = mono_class_get_parent ? mono_class_get_parent(klass) : nullptr;
  }
  return nullptr;
}

bool run_script(MonoObject *executor, const std::string &app, const char *label,
                const char *script, const char *url) {
  if (!executor || !mono_object_get_class || !mono_string_new || !Root_Domain)
    return false;
  MonoClass *klass = mono_object_get_class(executor);
  MonoMethod *eval = find_method_in_hierarchy(klass, "EvalScript", 2);
  if (!eval)
    eval = find_method_in_hierarchy(klass, "EvalScript", 3);
  if (!eval) {
    LOG_WARN("[RNPS] %s has no EvalScript for %s", app.c_str(), label);
    return false;
  }

  MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
  MonoRoot source(reinterpret_cast<MonoObject *>(mono_string_new(dom, script)));
  MonoRoot address(reinterpret_cast<MonoObject *>(mono_string_new(dom, url)));
  if (!source.get() || !address.get())
    return false;
  bool module = false;
  void *args[] = {source.get(), address.get(), &module};
  MonoObject *exception = nullptr;
  mono_runtime_invoke(eval, executor, args, &exception);
  if (!exception) {
    LOG_INFO("[RNPS] %s script ran in %s (%zu bytes)", label, app.c_str(),
             std::strlen(script));
    return true;
  }

  MonoRoot held(exception);
  MonoObject *inner = nullptr;
  std::string text =
      mono_object_to_string
          ? Mono_to_String(mono_object_to_string(exception, &inner))
          : "";
  if (inner || text.empty())
    text = "no exception text";
  if (text.size() > kMaxReport)
    text.resize(kMaxReport);
  LOG_ERROR("[RNPS] %s script failed in %s: %s", label, app.c_str(),
            text.c_str());
  return false;
}

std::string register_app(MonoObject *executor, bool home) {
  if (home)
    hub_ready.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> guard(apps_lock);
  size_t libraries = 0;
  for (const ScriptApp &app : script_apps)
    libraries += !app.home;

  for (auto it = script_apps.begin(); it != script_apps.end();) {
    const bool drop =
        home ? it->home : (!it->home && libraries >= kMaxLibraryApps);
    if (!drop) {
      ++it;
      continue;
    }
    libraries -= !it->home;
    if (mono_gchandle_free)
      mono_gchandle_free(it->executor);
    it = script_apps.erase(it);
  }

  const uint32_t handle =
      mono_gchandle_new ? mono_gchandle_new(executor, 0) : 0;
  script_apps.push_back({++last_instance, handle, home});
  save_handles();
  return std::string(kScriptGlobal) +
         ".__maxhenInstance = " + std::to_string(last_instance) + ";\n";
}

bool folder_app_bundle(const std::string &path) {
  return path.find(std::string("/") + kLibraryTitleId + "/") !=
             std::string::npos ||
         path.find(std::string("/") + kHomeUiTitleId + "/") !=
             std::string::npos;
}

void run_script_detour(MonoObject *executor, MonoObject *bundle) {
  if (executor && bundle && shellui_hooks_are_ready()) {
    const std::string target = string_property(bundle, "BundlePath");
    if (folder_app_bundle(target))
      run_script(executor, target, "Require capture", kCaptureJs,
                 "maxhen://capture.js");
  }

  if (RunScript_orig)
    RunScript_orig(executor, bundle);

  if (!executor || !shellui_hooks_are_ready())
    return;

  const std::string name = string_property(executor, "Name");
  const std::string path = string_property(bundle, "BundlePath");
  const std::string app = name.empty() ? path : name;

  if (path.find(std::string("/") + kLibraryTitleId + "/") !=
      std::string::npos) {
    const std::string script = register_app(executor, false) +
                               home_folders_data() + sort_global() + kCoreJs +
                               kLibraryJs;
    run_script(executor, app, "Library folder", script.c_str(),
               "maxhen://library_folder.js");
    return;
  }

  if (path.find(std::string("/") + kHomeUiTitleId + "/") == std::string::npos)
    return;

  unsigned version = 0;
  const std::string script = register_app(executor, true) +
                             home_folders_data(&version) + kCoreJs + kHomeJs +
                             kHubJs;
  if (run_script(executor, app, "Home folders", script.c_str(),
                 "maxhen://home_folders.js")) {
    home_folders_synced(version);
  }
}

void sync_folders(const std::string &args) {
  unsigned instance = 0, seen = 0;
  if (std::sscanf(args.c_str(), "%u %u", &instance, &seen) != 2)
    return;

  MonoObject *executor = nullptr;
  bool home = false;
  {
    std::lock_guard<std::mutex> guard(apps_lock);
    for (const ScriptApp &app : script_apps) {
      if (app.instance == instance) {
        executor = handle_target(app.executor);
        home = app.home;
      }
    }
  }

  MonoRoot held(executor);
  unsigned version = 0;
  const std::string script =
      executor ? home_folders_update(instance, seen, &version) : std::string();
  if (script.empty())
    return;

  if (run_script(executor, home ? "the home screen" : "the library",
                 "Folder sync", script.c_str(), "maxhen://folders_sync.js") &&
      home) {
    home_folders_synced(version);
  }
}

std::string js_string(const std::string &text) {
  std::string out = "\"";
  for (unsigned char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x20) {
      char escaped[8];
      std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
      out += escaped;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out + "\"";
}

void answer_search(const std::string &args) {
  const unsigned instance =
      static_cast<unsigned>(std::strtoul(args.c_str(), nullptr, 10));
  std::string text;
  const int state = take_search_result(text);
  if (state < 0)
    return;

  MonoObject *executor = nullptr;
  {
    std::lock_guard<std::mutex> guard(apps_lock);
    for (const ScriptApp &app : script_apps)
      if (app.instance == instance && !app.home)
        executor = handle_target(app.executor);
  }
  if (!executor)
    return;

  MonoRoot held(executor);
  const std::string script =
      std::string(kScriptGlobal) + ".__maxhenSearchDone(" + js_string(text) +
      ", " + (state ? "true" : "false") + ");\n";
  run_script(executor, "the library", "Search", script.c_str(),
             "maxhen://search.js");
}

void open_search(const std::string &args) {
  const size_t space = args.find(' ');
  const std::string current =
      space == std::string::npos ? "" : args.substr(space + 1);
  request_search_keyboard(current);
}

std::string build_hub_json() {
  const auto s = max::shellui::toolbox_hero::get_telemetry_summary(true);
  const auto cfg = shellui_settings();
  std::string svcs;
  auto add_svc = [&](bool on, const char *name) {
    if (!on) return;
    if (!svcs.empty()) svcs += ", ";
    svcs += name;
  };
  add_svc(cfg.svc_ftpsrv, "FTP");
  add_svc(cfg.klog_server_enabled, "Klog");
  add_svc(cfg.svc_binsrv, "BIN");
  add_svc(cfg.svc_shsrv, "SSH");
  add_svc(cfg.svc_gdbsrv, "GDB");
  add_svc(cfg.svc_rpcsrv, "RPC");
  if (svcs.empty()) svcs = "WebUI :9080";

  char ram_buf[48] = "--";
  if (s.ram_total_mb > 0 && s.ram_used_mb >= 0) {
    std::snprintf(ram_buf, sizeof(ram_buf), "%.1f/%.0fG",
                  static_cast<double>(s.ram_used_mb) / 1024.0,
                  static_cast<double>(s.ram_total_mb) / 1024.0);
  }
  char pt_buf[32] = "--";
  if (s.pt_free_pct >= 0)
    std::snprintf(pt_buf, sizeof(pt_buf), "%d%% free", s.pt_free_pct);

  cJSON *root = cJSON_CreateObject();
  if (!root)
    return "{}";
  cJSON_AddStringToObject(root, "ver", MAXHEN_VERSION);
  cJSON_AddStringToObject(root, "fw", s.fw_text.c_str());
  cJSON_AddStringToObject(root, "ip", s.ip_text.c_str());
  cJSON_AddNumberToObject(root, "cpu", s.cpu_temp > 0 ? s.cpu_temp : 0);
  cJSON_AddNumberToObject(root, "soc", s.soc_temp > 0 ? s.soc_temp : 0);
  cJSON_AddNumberToObject(root, "fan", s.fan_pct >= 0 ? s.fan_pct : 0);
  cJSON_AddStringToObject(root, "ram", ram_buf);
  cJSON_AddStringToObject(root, "pt", pt_buf);
  cJSON_AddStringToObject(root, "svcs", svcs.c_str());
  char *printed = cJSON_PrintUnformatted(root);
  std::string out = printed ? printed : "{}";
  if (printed)
    cJSON_free(printed);
  cJSON_Delete(root);
  return out;
}

void push_hub_telemetry(bool open_modal) {
  MonoObject *executor = nullptr;
  {
    std::lock_guard<std::mutex> guard(apps_lock);
    for (const ScriptApp &app : script_apps) {
      if (app.home) {
        executor = handle_target(app.executor);
        break;
      }
    }
  }
  if (!executor)
    return;
  MonoRoot held(executor);
  const std::string fn = open_modal ? "open" : "update";
  const std::string script =
      std::string("if (") + kScriptGlobal + ".__maxhenHub) " + kScriptGlobal +
      ".__maxhenHub." + fn + "(" + build_hub_json() + ");\n";
  run_script(executor, "HomeUI", "MaxHEN Hub", script.c_str(),
             "maxhen://hub_update.js");
}

void console_log_detour(MonoString *message, int level, void *error,
                        void *userarg) {
  if (shellui_hooks_are_ready() && message &&
      (!mono_string_length ||
       mono_string_length(message) >= static_cast<int>(sizeof(kLogTag)))) {
    const std::string text = Mono_to_String(message);
    if (text.compare(0, sizeof(kLogTag) - 1, kLogTag) == 0) {
      if (text.starts_with(kFoldersClose)) {
        max_bigapp_process_t proc{};
        if (max_resolve_running_bigapp(&proc) == 0 && proc.pid > 1)
          IPC_Client::get_instance(false).force_kill_pid(proc.pid);
        return;
      }
      if (text.starts_with(kFoldersSync)) {
        sync_folders(text.substr(sizeof(kFoldersSync) - 1));
        return;
      }
      if (text.starts_with(kSearchPoll)) {
        answer_search(text.substr(sizeof(kSearchPoll) - 1));
        return;
      }
      if (text.starts_with(kSearchOpen)) {
        open_search(text.substr(sizeof(kSearchOpen) - 1));
        return;
      }
      if (text.starts_with(kFoldersSort))
        remember_sort(text.substr(sizeof(kFoldersSort) - 1));
      if (text.starts_with(kFoldersSpaces))
        folder_note_spaces(text.substr(sizeof(kFoldersSpaces) - 1));
      if (text.starts_with(kHubReady)) {
        if (!hub_ready.exchange(true, std::memory_order_acq_rel))
          LOG_INFO("[RNPS] MaxHEN HomeUI Hub modal ready");
        return;
      }
      if (text.starts_with(kHubPoll)) {
        push_hub_telemetry(false);
        return;
      }
      if (text.starts_with(kFoldersReady)) {
        if (!folders_active.exchange(true, std::memory_order_acq_rel))
          LOG_INFO("[Folders] Home screen tile list patched; folders active");
      } else if (text.starts_with(kFolderOptions)) {
        remember_folder_options(text.substr(sizeof(kFolderOptions) - 1));
      }
      LOG_DEBUG("[RNPS] %s", text.c_str());
    }
  }
  if (ConsoleLog_orig)
    ConsoleLog_orig(message, level, error, userarg);
}

} // namespace

bool home_folders_active() {
  return folders_active.load(std::memory_order_acquire) ||
         apps_adopted.load(std::memory_order_acquire);
}

bool rn_scripts_adopted() {
  return apps_adopted.load(std::memory_order_acquire);
}

bool rnps_hub_ready() {
  return hub_ready.load(std::memory_order_acquire);
}

bool open_rnps_hub() {
  if (!rnps_hub_ready())
    return false;
  push_hub_telemetry(true);
  return true;
}

bool hook_rn_scripts(MonoImage *image) {
  adopt_or_release_apps();

  MonoClass *klass = nullptr;
  for (const char *name : {"JSJavaScriptExecutor", "JSCJavaScriptExecutor"}) {
    klass =
        image ? mono_class_from_name(image, kExecutorNamespace, name) : nullptr;
    if (klass)
      break;
  }
  if (!klass) {
    LOG_WARN("[Folders] No JavaScript executor class in %s", kExecutorNamespace);
    return false;
  }

  const uint64_t run =
      Get_Address_of_Method(image, klass, "RunScript", 1);
  DetourHandle run_handle{};
  if (!run || !InstallDetourWithHandle(
                  run, reinterpret_cast<void *>(&run_script_detour),
                  reinterpret_cast<void **>(&RunScript_orig), &run_handle,
                  false)) {
    LOG_WARN("[Folders] RunScript detour failed (addr=0x%llx)",
             static_cast<unsigned long long>(run));
    return false;
  }
  max::shellui::runtime().record_detour("Folders.RunScript", run_handle);

  const uint64_t log =
      Get_Address_of_Method(image, klass, "ConsoleLog", 4);
  DetourHandle log_handle{};
  if (log && InstallDetourWithHandle(
                 log, reinterpret_cast<void *>(&console_log_detour),
                 reinterpret_cast<void **>(&ConsoleLog_orig), &log_handle,
                 false)) {
    max::shellui::runtime().record_detour("Folders.ConsoleLog", log_handle);
  } else {
    LOG_WARN("[Folders] ConsoleLog detour failed (addr=0x%llx)",
             static_cast<unsigned long long>(log));
  }

  LOG_INFO("[Folders] Script hooks installed on %s",
           klass->name ? klass->name : "<executor>");
  return true;
}

} // namespace max::shellui::folders

#endif
