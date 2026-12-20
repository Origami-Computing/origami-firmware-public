/**
 * @file api_draw.cpp
 * @brief The kami.draw.* namespace — the widget drawing primitives.
 *
 * Every function appends a node to the "current scene" — a ui::scene::Scene*
 * held in the shared Lua registry by LuaVm::buildScene — so they no-op
 * outside a draw pass. This file owns that scene slot and the setKamiScene
 * accessor. It self-describes as the "draw" namespace via drawNamespace(),
 * which api.cpp wires into the registry.
 */

#include "widgets/api.h"
#include "widgets/api_registry.h"

#include "ui/scene.h"
#include <cstdio>
#include <cstring>

namespace widgets {

namespace {

// Registry is shared by all coroutines. Extra-space pointers would be copied
// on coroutine creation and could retain a stale surface after the draw ends.
static const char kSceneKey=0;
static const char kBitmapPins=0;
inline ui::scene::Scene* curScene(lua_State* L) {
    lua_rawgetp(L,LUA_REGISTRYINDEX,&kSceneKey);
    auto* scene=static_cast<ui::scene::Scene*>(lua_touserdata(L,-1));
    lua_pop(L,1);
    return scene;
}

// Convert a refused scene insertion into a protected Lua draw failure.
int drawResult(lua_State* L, ui::scene::Node* node) {
    return node ? 0 : luaL_error(L, "widget scene capacity exceeded");
}

inline uint16_t color565(lua_Integer v) { return (uint16_t)(v & 0xFFFF); }
inline ui::Rect rectArgs(lua_State* L, int i) {
    return ui::Rect{ (int16_t)luaL_checkinteger(L, i),
                     (int16_t)luaL_checkinteger(L, i + 1),
                     (int16_t)luaL_checkinteger(L, i + 2),
                     (int16_t)luaL_checkinteger(L, i + 3) };
}

// kami.draw.rgb(r, g, b) -> RGB565 integer. Authoring helper so widgets never hand-encode.
int l_rgb(lua_State* L) {
    int r = (int)luaL_checkinteger(L, 1) & 0xFF;
    int g = (int)luaL_checkinteger(L, 2) & 0xFF;
    int b = (int)luaL_checkinteger(L, 3) & 0xFF;
    lua_pushinteger(L, ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return 1;
}

// kami.draw.rect(id, x, y, w, h, color[, radius])
int l_rect(lua_State* L) {
    ui::scene::Scene* s = curScene(L);
    if (!s) return 0;
    return drawResult(L, s->addRect(luaL_checkstring(L, 1), rectArgs(L, 2),
               color565(luaL_checkinteger(L, 6)),
               (uint8_t)luaL_optinteger(L, 7, 0)));
}

inline ui::scene::TextAlign parseAlign(lua_State* L, int idx, ui::scene::TextAlign fallback = ui::scene::TextAlign::TopLeft) {
    const int t = lua_type(L, idx);
    if (t == LUA_TNONE || t == LUA_TNIL) return fallback;
    if (t == LUA_TNUMBER) {
        const lua_Integer v = lua_tointeger(L, idx);
        if (v >= 0 && v <= 2) return (ui::scene::TextAlign)v;
        return fallback;
    }
    if (t == LUA_TSTRING) {
        const char* s = lua_tostring(L, idx);
        if (strcmp(s, "center") == 0 || strcmp(s, "top_center") == 0) return ui::scene::TextAlign::TopCenter;
        if (strcmp(s, "middle") == 0 || strcmp(s, "middle_center") == 0) return ui::scene::TextAlign::MiddleCenter;
        return ui::scene::TextAlign::TopLeft;
    }
    return fallback;
}

struct FontSpec {
    ui::scene::TextFont kind = ui::scene::TextFont::Default;
    uint8_t bitmapFont = 1;
    uint8_t sizeOrPx = 1;
};

// Resolve font + size spec. When `preferSmooth` is true (text / textBlock / measureText),
// omitted font defaults to Smooth (18 px, or requested size if >= 12) and small sizes 1..6
// select Default bitmap font unless "smooth" is explicitly specified.
bool parseFontSpec(lua_State* L, int fontIdx, int sizeIdx, bool preferSmooth, FontSpec& out) {
    const int ft = lua_type(L, fontIdx);
    const int st = lua_type(L, sizeIdx);
    const bool hasSize = (st != LUA_TNONE && st != LUA_TNIL);
    const lua_Integer rawSize = hasSize ? luaL_checkinteger(L, sizeIdx) : 0;

    if (ft == LUA_TSTRING) {
        const char* name = lua_tostring(L, fontIdx);
        if (strcmp(name, "smooth") == 0 || strcmp(name, "proportional") == 0) {
            out.kind = ui::scene::TextFont::Smooth;
            const int px = hasSize ? (int)rawSize : 18;
            if (px < 12 || px > 60) {
                luaL_error(L, "smooth font size must be between 12 and 60");
                return false;
            }
            out.sizeOrPx = ui::scene::normalizeSmoothSize(px);
            return true;
        }
        if (strcmp(name, "default") == 0 || strcmp(name, "bitmap") == 0 || strcmp(name, "mono") == 0) {
            out.kind = ui::scene::TextFont::Default;
            out.bitmapFont = 1;
            const int sz = hasSize ? (int)rawSize : 1;
            out.sizeOrPx = (uint8_t)(sz < 1 ? 1 : (sz > 6 ? 6 : sz));
            return true;
        }
        luaL_error(L, "unknown font '%s' (expected 'smooth', 'default', 1, 2 or 4)", name);
        return false;
    }

    if (ft == LUA_TNUMBER) {
        const lua_Integer fnum = lua_tointeger(L, fontIdx);
        if (fnum != 1 && fnum != 2 && fnum != 4) {
            luaL_error(L, "label font must be 1, 2 or 4");
            return false;
        }
        out.kind = ui::scene::TextFont::Default;
        out.bitmapFont = (uint8_t)fnum;
        const int sz = hasSize ? (int)rawSize : 1;
        out.sizeOrPx = (uint8_t)(sz < 1 ? 1 : (sz > 6 ? 6 : sz));
        return true;
    }

    if (ft != LUA_TNONE && ft != LUA_TNIL) {
        luaL_error(L, "font must be a string or integer");
        return false;
    }

    if (preferSmooth) {
        if (!hasSize) {
            out.kind = ui::scene::TextFont::Smooth;
            out.sizeOrPx = 18;
            return true;
        }
        if (rawSize >= 12) {
            out.kind = ui::scene::TextFont::Smooth;
            out.sizeOrPx = ui::scene::normalizeSmoothSize((int)rawSize);
            return true;
        }
        out.kind = ui::scene::TextFont::Default;
        out.bitmapFont = 1;
        out.sizeOrPx = (uint8_t)(rawSize < 1 ? 1 : (rawSize > 6 ? 6 : rawSize));
        return true;
    }

    out.kind = ui::scene::TextFont::Default;
    out.bitmapFont = 1;
    const int sz = hasSize ? (int)rawSize : 1;
    out.sizeOrPx = (uint8_t)(sz < 1 ? 1 : (sz > 6 ? 6 : sz));
    return true;
}

void pinBufferForNode(lua_State* L, ui::scene::Scene* scene, int stringIdx) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, &kBitmapPins);
    lua_pushvalue(L, stringIdx);
    lua_rawseti(L, -2, (lua_Integer)scene->count() + 1);
    lua_pop(L, 1);
}

// kami.draw.label(id, x, y, w, h, text[, fg[, bg[, size[, align[, font]]]]])
// align: 0 top-left, 1 top-center, 2 middle-center (or "left"/"center"/"middle")
// font: 1, 2, 4 (default bitmap) or "smooth" (proportional smooth font, size 12..60)
int l_label(lua_State* L) {
    ui::scene::Scene* s = curScene(L);
    if (!s) return 0;
    const char* text = luaL_checkstring(L, 6);
    uint16_t fg = color565(luaL_optinteger(L, 7, 0xFFFF));
    uint16_t bg = color565(luaL_optinteger(L, 8, 0x0000));
    const ui::scene::TextAlign align = parseAlign(L, 10, ui::scene::TextAlign::TopLeft);
    FontSpec spec{};
    if (!parseFontSpec(L, 11, 9, false, spec)) return 0;
    ui::scene::Node* node = nullptr;
    if (spec.kind == ui::scene::TextFont::Smooth) {
        node = s->addSmoothLabel(luaL_checkstring(L, 1), rectArgs(L, 2), text, fg, bg, spec.sizeOrPx, align);
    } else {
        node = s->addLabel(luaL_checkstring(L, 1), rectArgs(L, 2), text, fg, bg, spec.sizeOrPx, align);
        if (node) node->font = spec.bitmapFont;
    }
    return drawResult(L, node);
}

// kami.draw.progress(id, x, y, w, h, value, max[, track[, fill]])
int l_progress(lua_State* L) {
    ui::scene::Scene* s = curScene(L);
    if (!s) return 0;
    uint32_t value = (uint32_t)luaL_checkinteger(L, 6);
    uint32_t maxv  = (uint32_t)luaL_checkinteger(L, 7);
    if (maxv == 0) maxv = 1;
    uint16_t track = color565(luaL_optinteger(L, 8, 0x2104));
    uint16_t fill  = color565(luaL_optinteger(L, 9, 0xFFFF));
    return drawResult(L, s->addProgressBar(luaL_checkstring(L, 1), rectArgs(L, 2), value, maxv, track, fill));
}

// kami.draw.circle(id, cx, cy, r, stroke[, strokeW[, fill[, filled]]])
int l_circle(lua_State* L) {
    ui::scene::Scene* s = curScene(L);
    if (!s) return 0;
    return drawResult(L, s->addCircle(luaL_checkstring(L, 1),
                 (int16_t)luaL_checkinteger(L, 2), (int16_t)luaL_checkinteger(L, 3),
                 (int16_t)luaL_checkinteger(L, 4),
                 color565(luaL_checkinteger(L, 5)),
                 (uint8_t)luaL_optinteger(L, 6, 1),
                 color565(luaL_optinteger(L, 7, 0)),
                 lua_toboolean(L, 8) != 0));
}

// kami.draw.line(id, x0, y0, x1, y1, color)
int l_line(lua_State* L) {
    ui::scene::Scene* s = curScene(L);
    if (!s) return 0;
    return drawResult(L, s->addLine(luaL_checkstring(L, 1),
               (int16_t)luaL_checkinteger(L, 2), (int16_t)luaL_checkinteger(L, 3),
               (int16_t)luaL_checkinteger(L, 4), (int16_t)luaL_checkinteger(L, 5),
               color565(luaL_checkinteger(L, 6))));
}

// Bounded asset decoding outside draw. Avoid thousands of Lua callbacks at startup.
int l_decodeMask(lua_State* L) {
    checkKamiExecution(L);
    if(isKamiDrawing(L))return luaL_error(L,"decode masks before drawing");
    if(lua_gettop(L)<1||lua_gettop(L)>2||lua_type(L,1)!=LUA_TSTRING)
        return luaL_error(L,"decodeMask expects hexadecimal text and optional mask encoding");
    bool rle=false, packed=false;
    if(lua_gettop(L)==2){
        if(lua_type(L,2)!=LUA_TSTRING)return luaL_error(L,"unknown mask encoding");
        size_t n;const char* encoding=lua_tolstring(L,2,&n);
        rle=n==3 && memcmp(encoding,"rle",3)==0;
        packed=n==4 && memcmp(encoding,"2bpp",4)==0;
        if(!rle&&!packed)return luaL_error(L,"unknown mask encoding");
    }
    size_t size;const char* hex=lua_tolstring(L,1,&size);
    if(size%(rle?4:2)||size>67200)return luaL_error(L,"invalid mask size");
    auto digit=[](char c)->int {return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:-1;};
    for(size_t i=0;i<size;++i)if(digit(hex[i])<0)return luaL_error(L,"invalid mask hex digit");
    auto byte=[&](size_t i)->uint8_t {return (digit(hex[i])<<4)|digit(hex[i+1]);};
    size_t output=0;
    if(rle){for(size_t i=0;i<size;i+=4){unsigned count=byte(i);if(!count||count>33600-output)return luaL_error(L,"invalid mask run length");output+=count;}}
    else output=packed?size:size/2;
    if(output>33600)return luaL_error(L,"decoded mask too large");
    luaL_Buffer buffer;char* bytes=luaL_buffinitsize(L,&buffer,output);
    size_t cursor=0;
    for(size_t i=0;i<size;i+=rle?4:2){unsigned count=rle?byte(i):1;uint8_t value=byte(i+(rle?2:0));if(packed){
        bytes[cursor++]=(((value>>6)&3)*5<<4)|(((value>>4)&3)*5);
        bytes[cursor++]=(((value>>2)&3)*5<<4)|((value&3)*5);
    }else{memset(bytes+cursor,value,count);cursor+=count;}}
    luaL_pushresultsize(&buffer,output);checkKamiExecution(L);return 1;
}

// Immutable packed mask; pin the Lua string through scene rendering and GC.
// Row-major, MSB-first, each row padded to whole bytes. No filesystem I/O.
int l_bitmap(lua_State* L) {
    auto* scene=curScene(L);if(!scene)return 0;
    const char* id=luaL_checkstring(L,1);
    auto rect=rectArgs(L,2);
    if(luaL_checkinteger(L,4)<1||luaL_checkinteger(L,4)>280||
       luaL_checkinteger(L,5)<1||luaL_checkinteger(L,5)>240)
        return luaL_error(L,"bitmap destination exceeds screen bounds");
    const auto width=luaL_checkinteger(L,7),height=luaL_checkinteger(L,8);
    if(width<1||width>280||height<1||height>240)return luaL_error(L,"bitmap dimensions exceed screen bounds");
    if(lua_type(L,6)!=LUA_TSTRING)return luaL_error(L,"bitmap pixels must be a packed string");
    size_t size;const auto* pixels=(const uint8_t*)lua_tolstring(L,6,&size);
    const auto bpp=luaL_optinteger(L,11,1);
    if(bpp!=1&&bpp!=4)return luaL_error(L,"bitmap depth must be 1 or 4");
    if(size!=size_t((width*bpp+7)/8)*size_t(height))return luaL_error(L,"bitmap byte count does not match dimensions");
    const auto fg=color565(luaL_checkinteger(L,9)),bg=color565(luaL_checkinteger(L,10));
    lua_rawgetp(L,LUA_REGISTRYINDEX,&kBitmapPins);
    lua_pushvalue(L,6);lua_rawseti(L,-2,scene->count()+1);lua_pop(L,1);
    auto* node=scene->addBitmap(id,rect,pixels,width,height,fg,bg,0,bpp);
    if(node) node->bitmapTransparent=lua_toboolean(L,12) && bpp==4;
    return drawResult(L,node);
}

// kami.draw.polyline(points, color[, width[, z]])
// kami.draw.polyline(id, points, color[, width[, z]])
// points: {{x0,y0},{x1,y1},...} or {{x=x0,y=y0},...} or flat {x0,y0,x1,y1,...}
int l_polyline(lua_State* L) {
    auto* scene = curScene(L);
    if (!scene) return 0;

    char autoId[32];
    const char* id = nullptr;
    int base = 1;
    if (lua_type(L, 1) == LUA_TSTRING) {
        id = lua_tostring(L, 1);
        base = 2;
    } else {
        snprintf(autoId, sizeof(autoId), "poly.%u", (unsigned)scene->count());
        id = autoId;
    }

    luaL_checktype(L, base, LUA_TTABLE);
    const uint16_t color = color565(luaL_checkinteger(L, base + 1));
    const lua_Integer rawWidth = luaL_optinteger(L, base + 2, 1);
    if (rawWidth < 1 || rawWidth > 8) return luaL_error(L, "polyline width must be 1..8");
    const uint8_t z = (uint8_t)luaL_optinteger(L, base + 3, 0);

    const lua_Integer tableLen = (lua_Integer)lua_rawlen(L, base);
    if (tableLen < 2) return luaL_error(L, "polyline requires at least 2 points");

    constexpr uint16_t kMaxCallPoints = 256;
    ui::scene::Point pts[kMaxCallPoints];
    uint16_t count = 0;

    lua_rawgeti(L, base, 1);
    const bool pairTables = (lua_type(L, -1) == LUA_TTABLE);
    lua_pop(L, 1);

    if (pairTables) {
        if (tableLen > (lua_Integer)kMaxCallPoints) {
            return luaL_error(L, "polyline exceeds maximum 256 points");
        }
        for (lua_Integer i = 1; i <= tableLen; ++i) {
            lua_rawgeti(L, base, i);
            if (lua_type(L, -1) != LUA_TTABLE) {
                lua_pop(L, 1);
                return luaL_error(L, "polyline point %d must be a table", (int)i);
            }
            int isNumX = 0, isNumY = 0;
            lua_rawgeti(L, -1, 1);
            lua_Integer px = lua_tointegerx(L, -1, &isNumX);
            lua_pop(L, 1);
            if (!isNumX) {
                lua_getfield(L, -1, "x");
                px = lua_tointegerx(L, -1, &isNumX);
                lua_pop(L, 1);
            }
            lua_rawgeti(L, -1, 2);
            lua_Integer py = lua_tointegerx(L, -1, &isNumY);
            lua_pop(L, 1);
            if (!isNumY) {
                lua_getfield(L, -1, "y");
                py = lua_tointegerx(L, -1, &isNumY);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            if (!isNumX || !isNumY) {
                return luaL_error(L, "polyline point %d requires numeric x,y", (int)i);
            }
            pts[count++] = {(int16_t)px, (int16_t)py};
        }
    } else {
        if ((tableLen % 2) != 0 || tableLen < 4) {
            return luaL_error(L, "flat polyline requires even coordinate count >= 4");
        }
        const lua_Integer nPts = tableLen / 2;
        if (nPts > (lua_Integer)kMaxCallPoints) {
            return luaL_error(L, "polyline exceeds maximum 256 points");
        }
        for (lua_Integer i = 0; i < nPts; ++i) {
            int isNumX = 0, isNumY = 0;
            lua_rawgeti(L, base, i * 2 + 1);
            const lua_Integer px = lua_tointegerx(L, -1, &isNumX);
            lua_pop(L, 1);
            lua_rawgeti(L, base, i * 2 + 2);
            const lua_Integer py = lua_tointegerx(L, -1, &isNumY);
            lua_pop(L, 1);
            if (!isNumX || !isNumY) {
                return luaL_error(L, "polyline coordinates must be integers");
            }
            pts[count++] = {(int16_t)px, (int16_t)py};
        }
    }

    return drawResult(L, scene->addPolyline(id, pts, count, color, (uint8_t)rawWidth, z));
}

// kami.draw.image(x, y, w, h, data[, format[, srcW, srcH[, sx, sy, sw, sh]]])
// kami.draw.image(id, x, y, w, h, data[, format[, srcW, srcH[, sx, sy, sw, sh]]])
// format: "rgb565" (default), "rgb565le", "rgb565be", "jpeg" / "jpg"
int l_image(lua_State* L) {
    auto* scene = curScene(L);
    if (!scene) return 0;

    char autoId[32];
    const char* id = nullptr;
    int base = 1;
    if (lua_type(L, 1) == LUA_TSTRING) {
        id = lua_tostring(L, 1);
        base = 2;
    } else {
        snprintf(autoId, sizeof(autoId), "img.%u", (unsigned)scene->count());
        id = autoId;
    }

    const ui::Rect rect = rectArgs(L, base);
    if (rect.w < 1 || rect.w > 280 || rect.h < 1 || rect.h > 240) {
        return luaL_error(L, "image destination exceeds screen bounds");
    }
    const int dataIdx = base + 4;
    if (lua_type(L, dataIdx) != LUA_TSTRING) {
        return luaL_error(L, "image data must be a packed byte string");
    }
    size_t byteLen = 0;
    const uint8_t* data = reinterpret_cast<const uint8_t*>(lua_tolstring(L, dataIdx, &byteLen));

    ui::scene::ImageFormat fmt = ui::scene::ImageFormat::Rgb565;
    const int fmtIdx = base + 5;
    if (lua_type(L, fmtIdx) != LUA_TNONE && lua_type(L, fmtIdx) != LUA_TNIL) {
        if (lua_type(L, fmtIdx) != LUA_TSTRING) {
            return luaL_error(L, "image format must be a string");
        }
        const char* fstr = lua_tostring(L, fmtIdx);
        if (strcmp(fstr, "rgb565") == 0 || strcmp(fstr, "rgb565le") == 0) {
            fmt = ui::scene::ImageFormat::Rgb565;
        } else if (strcmp(fstr, "rgb565be") == 0) {
            fmt = ui::scene::ImageFormat::Rgb565Be;
        } else if (strcmp(fstr, "jpeg") == 0 || strcmp(fstr, "jpg") == 0) {
            fmt = ui::scene::ImageFormat::Jpeg;
        } else {
            return luaL_error(L, "unknown image format '%s'", fstr);
        }
    }

    uint16_t srcW = 0, srcH = 0;
    ui::Rect tile = {0, 0, 0, 0};
    if (fmt == ui::scene::ImageFormat::Jpeg) {
        if (byteLen < 4 || byteLen > 256u * 1024u || data[0] != 0xFF || data[1] != 0xD8) {
            return luaL_error(L, "invalid JPEG image payload");
        }
        srcW = (uint16_t)luaL_optinteger(L, base + 6, 0);
        srcH = (uint16_t)luaL_optinteger(L, base + 7, 0);
    } else {
        const lua_Integer sw = luaL_optinteger(L, base + 6, rect.w);
        const lua_Integer sh = luaL_optinteger(L, base + 7, rect.h);
        if (sw < 1 || sw > 512 || sh < 1 || sh > 512) {
            return luaL_error(L, "image source dimensions out of bounds");
        }
        srcW = (uint16_t)sw;
        srcH = (uint16_t)sh;
        const size_t expectedBytes = (size_t)srcW * (size_t)srcH * 2u;
        if (byteLen < expectedBytes) {
            return luaL_error(L, "image byte count does not match RGB565 dimensions");
        }
    }

    if (lua_gettop(L) >= base + 11) {
        tile = rectArgs(L, base + 8);
        if (fmt != ui::scene::ImageFormat::Jpeg) {
            if (tile.w <= 0 || tile.h <= 0 || tile.x < 0 || tile.y < 0 ||
                (int)tile.x + (int)tile.w > (int)srcW || (int)tile.y + (int)tile.h > (int)srcH) {
                return luaL_error(L, "image tile rect exceeds source bounds");
            }
        }
    }

    // Pin the Lua byte string in registry so GC never frees pixels before render.
    pinBufferForNode(L, scene, dataIdx);
    auto* node = scene->addImage(id, rect, data, byteLen, srcW, srcH, fmt, tile);
    return drawResult(L, node);
}

// Parse optional options table for text / textBlock / measureText.
void parseTextOptsTable(lua_State* L, int idx, bool preferSmooth,
                        FontSpec& fontSpec, uint16_t& fg, uint16_t& bg,
                        bool& hasBg, bool& clearBg, bool& hasClearBg,
                        ui::scene::TextAlign& align, uint8_t& linePitch,
                        int16_t& optW, int16_t& optH, uint8_t& z, const char*& optId) {
    lua_getfield(L, idx, "fg");
    if (!lua_isnil(L, -1)) fg = color565(luaL_checkinteger(L, -1));
    lua_pop(L, 1);

    lua_getfield(L, idx, "color");
    if (!lua_isnil(L, -1)) fg = color565(luaL_checkinteger(L, -1));
    lua_pop(L, 1);

    lua_getfield(L, idx, "bg");
    if (!lua_isnil(L, -1)) { bg = color565(luaL_checkinteger(L, -1)); hasBg = true; }
    lua_pop(L, 1);

    lua_getfield(L, idx, "clearBg");
    if (!lua_isnil(L, -1)) { clearBg = lua_toboolean(L, -1) != 0; hasClearBg = true; }
    lua_pop(L, 1);

    lua_getfield(L, idx, "align");
    align = parseAlign(L, -1, align);
    lua_pop(L, 1);

    lua_getfield(L, idx, "linePitch");
    if (!lua_isnil(L, -1)) linePitch = (uint8_t)luaL_checkinteger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, idx, "w");
    if (!lua_isnil(L, -1)) optW = (int16_t)luaL_checkinteger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, idx, "h");
    if (!lua_isnil(L, -1)) optH = (int16_t)luaL_checkinteger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, idx, "z");
    if (!lua_isnil(L, -1)) z = (uint8_t)luaL_checkinteger(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, idx, "id");
    if (lua_type(L, -1) == LUA_TSTRING) optId = lua_tostring(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, idx, "font");
    const int fontSlot = lua_gettop(L);
    lua_getfield(L, idx, "size");
    const int sizeSlot = lua_gettop(L);
    parseFontSpec(L, fontSlot, sizeSlot, preferSmooth, fontSpec);
    lua_pop(L, 2);
}

// kami.draw.text(x, y, text, color[, sizeOrOpts[, bg[, align[, font]]]])
// kami.draw.text(id, x, y, w, h, text[, fg[, bg[, size[, align[, font]]]]])
int l_text(lua_State* L) {
    auto* scene = curScene(L);
    if (!scene) return 0;

    char autoId[32];
    const char* id = nullptr;
    ui::Rect rect = {0, 0, 0, 0};
    const char* text = nullptr;
    uint16_t fg = 0xFFFF, bg = 0x0000;
    bool hasBg = false, clearBg = false, hasClearBg = false;
    ui::scene::TextAlign align = ui::scene::TextAlign::TopLeft;
    uint8_t linePitch = 0, z = 0;
    FontSpec spec{};

    if (lua_type(L, 1) == LUA_TSTRING) {
        // id-first rect form: (id, x, y, w, h, text[, fg[, bg[, size[, align[, font]]]]])
        id = lua_tostring(L, 1);
        rect = rectArgs(L, 2);
        text = luaL_checkstring(L, 6);
        fg = color565(luaL_optinteger(L, 7, 0xFFFF));
        bg = color565(luaL_optinteger(L, 8, 0x0000));
        clearBg = true;
        align = parseAlign(L, 10, ui::scene::TextAlign::TopLeft);
        if (!parseFontSpec(L, 11, 9, true, spec)) return 0;
    } else {
        // concise coordinate form: (x, y, text, color[, sizeOrOpts[, bg[, align[, font]]]])
        snprintf(autoId, sizeof(autoId), "text.%u", (unsigned)scene->count());
        id = autoId;
        rect.x = (int16_t)luaL_checkinteger(L, 1);
        rect.y = (int16_t)luaL_checkinteger(L, 2);
        text = luaL_checkstring(L, 3);
        fg = color565(luaL_optinteger(L, 4, 0xFFFF));
        if (lua_type(L, 5) == LUA_TTABLE) {
            int16_t optW = 0, optH = 0;
            const char* optId = nullptr;
            parseTextOptsTable(L, 5, true, spec, fg, bg, hasBg, clearBg, hasClearBg,
                               align, linePitch, optW, optH, z, optId);
            if (optId) id = optId;
            rect.w = optW;
            rect.h = optH;
        } else {
            if (lua_type(L, 6) != LUA_TNONE && lua_type(L, 6) != LUA_TNIL) {
                bg = color565(luaL_checkinteger(L, 6));
                hasBg = true;
            }
            align = parseAlign(L, 7, ui::scene::TextAlign::TopLeft);
            if (!parseFontSpec(L, 8, 5, true, spec)) return 0;
        }
        const ui::scene::TextMetrics m = ui::scene::measureText(text, spec.kind, spec.sizeOrPx);
        if (rect.w <= 0) rect.w = m.width > 0 ? m.width : 1;
        if (rect.h <= 0) rect.h = m.height > 0 ? m.height : 1;
        if (!hasClearBg) clearBg = hasBg;
    }

    ui::scene::Node* node = nullptr;
    if (spec.kind == ui::scene::TextFont::Smooth) {
        node = scene->addSmoothLabel(id, rect, text, fg, bg, spec.sizeOrPx, align, z);
    } else {
        node = scene->addLabel(id, rect, text, fg, bg, spec.sizeOrPx, align, z);
        if (node) node->font = spec.bitmapFont;
    }
    if (node) node->clearTextBg = clearBg;
    return drawResult(L, node);
}

// kami.draw.textBlock(x, y, w, h, text[, fg[, bg[, size[, align[, font[, linePitch]]]]]])
// kami.draw.textBlock(id, x, y, w, h, text[, fg[, bg[, size[, align[, font[, linePitch]]]]]])
// Also accepts an options table right after `text`: textBlock([id,] x, y, w, h, text, opts)
// Returns (measuredHeight, lineCount).
int l_textBlock(lua_State* L) {
    auto* scene = curScene(L);
    if (!scene) return 0;

    char autoId[32];
    const char* id = nullptr;
    int base = 1;
    if (lua_type(L, 1) == LUA_TSTRING) {
        id = lua_tostring(L, 1);
        base = 2;
    } else {
        snprintf(autoId, sizeof(autoId), "tb.%u", (unsigned)scene->count());
        id = autoId;
    }

    ui::Rect rect = rectArgs(L, base);
    if (rect.w <= 0 || rect.w > 280) {
        return luaL_error(L, "textBlock width must be 1..280");
    }
    const char* text = luaL_checkstring(L, base + 4);
    uint16_t fg = 0xFFFF, bg = 0x0000;
    bool hasBg = false, clearBg = false, hasClearBg = false;
    ui::scene::TextAlign align = ui::scene::TextAlign::TopLeft;
    uint8_t linePitch = 0, z = 0;
    FontSpec spec{};

    const int optStart = base + 5;
    if (lua_type(L, optStart) == LUA_TTABLE) {
        int16_t optW = 0, optH = 0;
        const char* optId = nullptr;
        parseTextOptsTable(L, optStart, true, spec, fg, bg, hasBg, clearBg, hasClearBg,
                           align, linePitch, optW, optH, z, optId);
        if (optId) id = optId;
        if (!hasClearBg) clearBg = hasBg;
    } else {
        fg = color565(luaL_optinteger(L, optStart, 0xFFFF));
        if (lua_type(L, optStart + 1) != LUA_TNONE && lua_type(L, optStart + 1) != LUA_TNIL) {
            bg = color565(luaL_checkinteger(L, optStart + 1));
            hasBg = true;
        }
        align = parseAlign(L, optStart + 3, ui::scene::TextAlign::TopLeft);
        if (!parseFontSpec(L, optStart + 4, optStart + 2, true, spec)) return 0;
        linePitch = (uint8_t)luaL_optinteger(L, optStart + 5, 0);
        clearBg = hasBg;
    }

    const ui::scene::TextMetrics metrics = ui::scene::measureTextBlock(
        text, rect.w, spec.kind, spec.sizeOrPx, linePitch);
    if (rect.h <= 0) rect.h = metrics.height;

    auto* node = scene->addTextBlock(id, rect, text, fg, bg,
                                     spec.kind, spec.sizeOrPx, align, metrics.linePitch, z);
    if (!node) return luaL_error(L, "widget scene capacity exceeded");
    if (spec.kind == ui::scene::TextFont::Default) node->font = spec.bitmapFont;
    node->clearTextBg = clearBg;
    lua_pushinteger(L, metrics.height);
    lua_pushinteger(L, metrics.lineCount);
    return 2;
}

// kami.draw.measureText(text[, sizeOrOpts[, font[, maxWidth[, linePitch]]]])
// Pure measurement; works inside or outside widget.draw().
// Returns (width, height, lineCount).
int l_measureText(lua_State* L) {
    const char* text = luaL_checkstring(L, 1);
    FontSpec spec{};
    int16_t maxWidth = 0;
    uint8_t linePitch = 0;

    if (lua_type(L, 2) == LUA_TTABLE) {
        lua_getfield(L, 2, "maxWidth");
        if (!lua_isnil(L, -1)) maxWidth = (int16_t)luaL_checkinteger(L, -1);
        lua_pop(L, 1);

        lua_getfield(L, 2, "linePitch");
        if (!lua_isnil(L, -1)) linePitch = (uint8_t)luaL_checkinteger(L, -1);
        lua_pop(L, 1);

        lua_getfield(L, 2, "font");
        const int fontSlot = lua_gettop(L);
        lua_getfield(L, 2, "size");
        const int sizeSlot = lua_gettop(L);
        if (!parseFontSpec(L, fontSlot, sizeSlot, true, spec)) return 0;
        lua_pop(L, 2);
    } else {
        if (!parseFontSpec(L, 3, 2, true, spec)) return 0;
        maxWidth = (int16_t)luaL_optinteger(L, 4, 0);
        linePitch = (uint8_t)luaL_optinteger(L, 5, 0);
    }

    const ui::scene::TextMetrics m = (maxWidth > 0)
        ? ui::scene::measureTextBlock(text, maxWidth, spec.kind, spec.sizeOrPx, linePitch)
        : ui::scene::measureText(text, spec.kind, spec.sizeOrPx);
    lua_pushinteger(L, m.width);
    lua_pushinteger(L, m.height);
    lua_pushinteger(L, m.lineCount);
    return 3;
}

const luaL_Reg kDrawFns[] = {
    { "decodeMask",  l_decodeMask },
    { "bitmap",      l_bitmap },
    { "rgb",         l_rgb },
    { "rect",        l_rect },
    { "label",       l_label },
    { "text",        l_text },
    { "textBlock",   l_textBlock },
    { "measureText", l_measureText },
    { "progress",    l_progress },
    { "circle",      l_circle },
    { "line",        l_line },
    { "polyline",    l_polyline },
    { "image",       l_image },
    { nullptr,       nullptr },
};

// Reset the scene slot when a fresh VM opens.
void drawOnOpen(lua_State* L) { setKamiScene(L,nullptr); lua_createtable(L,ui::scene::Scene::kMaxNodes,0);lua_rawsetp(L,LUA_REGISTRYINDEX,&kBitmapPins); }

}  // namespace

// Wired into the registry by api.cpp (explicit accessor → linker-safe).
const api::Namespace& drawNamespace() {
    static const api::Namespace ns{ "draw", kDrawFns, drawOnOpen, nullptr, nullptr };
    return ns;
}

bool isKamiDrawing(lua_State* L) { return curScene(L)!=nullptr; }

void setKamiScene(lua_State* L, ui::scene::Scene* scene) {
    lua_pushlightuserdata(L,scene);
    lua_rawsetp(L,LUA_REGISTRYINDEX,&kSceneKey);
}

}  // namespace widgets
