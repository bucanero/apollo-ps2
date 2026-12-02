#include <ft2build.h>
#include <freetype/freetype.h>
#include <SDL2/SDL.h>

#include "types.h"
#include "ttf_render.h"
#include "menu.h"
#include "sjis.h"

/******************************************************************************************************************************************************/
/* TTF functions to load and convert fonts                                                                                                             */
/******************************************************************************************************************************************************/

static int ttf_inited = 0;

static FT_Library freetype;
static FT_Face face[4];
static int f_face[4] = {0, 0, 0, 0};

int skip_icon(int x, int y, char c);

int TTFLoadFont(int set, const char * path, void * from_memory, int size_from_memory)
{
   
    if(!ttf_inited)
        FT_Init_FreeType(&freetype);
    ttf_inited = 1;

    f_face[set] = 0;

    if(path) {
        if((access(path, F_OK) < 0) || FT_New_Face(freetype, path, 0, &face[set]) != 0) return -1;
    } else {
        if(FT_New_Memory_Face(freetype, from_memory, size_from_memory, 0, &face[set])) return -1;
    }

    f_face[set] = 1;

    return 0;
}

/* release all */

void TTFUnloadFont(void)
{
   if(!ttf_inited) return;
   FT_Done_FreeType(freetype);
   ttf_inited = 0;
}

// constructor dinamico de fuentes 32 x 32

typedef struct ttf_dyn {
    u32 ttf;
    SDL_Texture *text;          // white; tinted when drawn
    u32 r_use;
    u16 y_start;
    u16 width;
    u16 height;
    u16 flags;

} ttf_dyn;

// cached glyphs, 32x32 each. ASCII (0-127) are drawn into one atlas texture
// (16 x 8 slots, 512x256 RGBA: 512 KB), so a line of text is one draw call.
// The others (128+) are a texture each, 4 KB of EE RAM, so that cache tops
// out at 2.5 MB; a screen of Japanese titles needs a few hundred.
#define MAX_CHARS 768
#define TEX_SZ 32

#define ATLAS_COLS  16
#define ATLAS_W     (ATLAS_COLS * TEX_SZ)
#define ATLAS_H     ((128 / ATLAS_COLS) * TEX_SZ)

static SDL_Texture *atlas = NULL;

// queued atlas glyphs, drawn with a single SDL_RenderGeometry() call
#define BATCH_GLYPHS 256

static SDL_Vertex batch_vtx[BATCH_GLYPHS * 4];
static int batch_idx[BATCH_GLYPHS * 6];
static int batch_glyphs = 0;

static ttf_dyn ttf_font_datas[MAX_CHARS];

static u32 r_use= 0;

float Y_ttf = 0.0f;
float Z_ttf = 0.0f;

static int Win_X_ttf = 0;
static int Win_Y_ttf = 0;
static int Win_W_ttf = SCREEN_WIDTH;
static int Win_H_ttf = SCREEN_HEIGHT;


static u32 Win_flag = 0;

void set_ttf_window(int x, int y, int width, int height, u32 mode)
{
    Win_X_ttf = x;
    Win_Y_ttf = y;
    Win_W_ttf = width;
    Win_H_ttf = height;
    Win_flag = mode;
    Y_ttf = 0.0f;
    Z_ttf = 0.0f;
   
}

u16 * init_ttf_table(u8 *texture)
{
    int n;

    r_use= 0;
    for(n= 0; n <  MAX_CHARS; n++) {
        memset(&ttf_font_datas[n], 0, sizeof(ttf_dyn));
    }

    return (u16*)texture;

}

void reset_ttf_frame(void)
{
    int n;

    for(n = 0; n < MAX_CHARS; n++) {
        
        ttf_font_datas[n].flags &= 1;

    }

    r_use++;

}
static void DrawBox_ttf(float x, float y, float z, float w, float h, u32 rgba)
{
    SDL_FRect rect = {
        .x = x,
        .y = y,
        .w = w,
        .h = h,
    };

    SDL_SetRenderDrawColor(renderer, RGBA_R(rgba), RGBA_G(rgba), RGBA_B(rgba), RGBA_A(rgba));
    SDL_RenderFillRectF(renderer, &rect);
}

static SDL_Texture* create_texture(const u8* bitmap)
{
    u32 buf[TEX_SZ * TEX_SZ];

    for (int i = 0; i < TEX_SZ*TEX_SZ; i++)
        buf[i] = bitmap[i] ? (0x00FFFFFF | (bitmap[i] << 24)) : 0;

    SDL_Surface* surface = SDL_CreateRGBSurfaceFrom((void*) buf, TEX_SZ, TEX_SZ, 32, 4 * TEX_SZ, 0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000);
    SDL_Texture* sdl_tex = SDL_CreateTextureFromSurface(renderer, surface);
    SDL_SetTextureBlendMode(sdl_tex, SDL_BLENDMODE_BLEND);
    SDL_FreeSurface(surface);

    return (sdl_tex);
}

static void fill_glyph_pixels(u32* buf, const u8* bitmap)
{
    for (int i = 0; i < TEX_SZ*TEX_SZ; i++)
        buf[i] = bitmap[i] ? (0x00FFFFFF | (bitmap[i] << 24)) : 0;
}

static SDL_Texture* get_atlas(void)
{
    void *pixels;
    int pitch;

    if (atlas)
        return atlas;

    atlas = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, ATLAS_W, ATLAS_H);
    if (!atlas)
        return NULL;

    SDL_SetTextureBlendMode(atlas, SDL_BLENDMODE_BLEND);
    if (SDL_LockTexture(atlas, NULL, &pixels, &pitch) == 0)
    {
        memset(pixels, 0, pitch * ATLAS_H);
        SDL_UnlockTexture(atlas);
    }

    return atlas;
}

// Puts an ASCII glyph in its atlas slot
static int atlas_store(int slot, const u8* bitmap)
{
    u32 buf[TEX_SZ * TEX_SZ];
    SDL_Rect rect = { (slot % ATLAS_COLS) * TEX_SZ, (slot / ATLAS_COLS) * TEX_SZ, TEX_SZ, TEX_SZ };

    if (!get_atlas())
        return 0;

    fill_glyph_pixels(buf, bitmap);
    return (SDL_UpdateTexture(atlas, &rect, buf, TEX_SZ * 4) == 0);
}

// Draws the queued atlas glyphs: before anything else is drawn, so the order stays
static void flush_glyphs(void)
{
    if (!batch_glyphs)
        return;

    SDL_RenderGeometry(renderer, atlas, batch_vtx, batch_glyphs * 4, batch_idx, batch_glyphs * 6);
    batch_glyphs = 0;
}

static void queue_glyph(int slot, float x, float y, float w, float h, u32 rgba)
{
    // the glyphs are white: the vertex colour gives the text its colour
    SDL_Color color = { RGBA_R(rgba), RGBA_G(rgba), RGBA_B(rgba), RGBA_A(rgba) };
    // half a texel in, so nearest sampling at the edges never reads the next slot
    float u0 = ((slot % ATLAS_COLS) * TEX_SZ + 0.5f) / ATLAS_W;
    float v0 = ((slot / ATLAS_COLS) * TEX_SZ + 0.5f) / ATLAS_H;
    float u1 = u0 + (TEX_SZ - 1.0f) / ATLAS_W;
    float v1 = v0 + (TEX_SZ - 1.0f) / ATLAS_H;

    if (batch_glyphs == BATCH_GLYPHS)
        flush_glyphs();

    SDL_Vertex *v = &batch_vtx[batch_glyphs * 4];
    int *i = &batch_idx[batch_glyphs * 6];
    int base = batch_glyphs * 4;

    v[0] = (SDL_Vertex) { { x, y }, color, { u0, v0 } };
    v[1] = (SDL_Vertex) { { x + w, y }, color, { u1, v0 } };
    v[2] = (SDL_Vertex) { { x + w, y + h }, color, { u1, v1 } };
    v[3] = (SDL_Vertex) { { x, y + h }, color, { u0, v1 } };

    i[0] = base; i[1] = base + 1; i[2] = base + 2;
    i[3] = base; i[4] = base + 2; i[5] = base + 3;

    batch_glyphs++;
}

static void DrawTextBox_ttf(SDL_Texture* bitmap, float x, float y, float z, float w, float h, u32 rgba, float tx, float ty)
{
    SDL_FRect dest = {
        .x = x,
        .y = y,
        .w = w,
        .h = h,
    };

    // the glyph is white: the colour mod gives the text its colour
    SDL_SetTextureColorMod(bitmap, RGBA_R(rgba), RGBA_G(rgba), RGBA_B(rgba));
    SDL_SetTextureAlphaMod(bitmap, RGBA_A(rgba));
    SDL_RenderCopyF(renderer, bitmap, NULL, &dest);
}

#define TTF_UX 30 * (TEX_SZ /32)
#define TTF_UY 24 * (TEX_SZ /32)


// BIOS font glyphs (Japanese) fill the em box: TTF_UY pixels, from the
// ideographic top (7/8 em above the baseline, row TTF_UY - 1)
#define KROM_EM TTF_UY
#define KROM_Y  (TTF_UY - 1 - (TTF_UY * 7 / 8))

// Draws a character into its cache slot, from the TTF fonts or else the BIOS
// font. Returns 0 if none has it.
static int build_glyph(ttf_dyn* g, int slot_index, u32 chr)
{
    u8 bitmap[TEX_SZ * TEX_SZ];
    FT_GlyphSlot slot = NULL;
    FT_UInt index;
    int n, m, ww;

    memset(bitmap, 0, sizeof(bitmap));

    for(n = 0; n < 4 && !slot; n++) {
        if(!f_face[n]) continue;

        FT_Set_Pixel_Sizes(face[n], TTF_UX, TTF_UY);
        if((index = FT_Get_Char_Index(face[n], chr)) != 0 && !FT_Load_Glyph(face[n], index, FT_LOAD_RENDER))
            slot = face[n]->glyph;
    }

    if(slot) {
        int y_correction = TTF_UY - 1 - slot->bitmap_top;
        if(y_correction < 0) y_correction = 0;

        g->y_start = y_correction;
        g->height = slot->bitmap.rows;
        g->width = slot->bitmap.width;

        for(n = 0, ww = 0; n < slot->bitmap.rows && n < TEX_SZ; n++, ww += slot->bitmap.width)
            for(m = 0; m < slot->bitmap.width && m < TEX_SZ; m++)
                bitmap[n * TEX_SZ + m] = slot->bitmap.buffer[ww + m];
    }
    else if(krom_render(chr, bitmap, TEX_SZ, KROM_EM)) {
        g->y_start = KROM_Y;
        g->height = g->width = KROM_EM;
    }
    else return 0;

    // ASCII goes in the atlas
    if(slot_index < 128) {
        g->text = NULL;
        g->flags = atlas_store(slot_index, bitmap);
        return g->flags;
    }

    // a reused slot still has the texture of the character it held
    if(g->text) SDL_DestroyTexture(g->text);

    g->text = create_texture(bitmap);
    g->flags = (g->text != NULL);

    return g->flags;
}

int display_ttf_string(int posx, int posy, const char *string, u32 color, u32 bkcolor, int sw, int sh, int (*DrawIcon_cb)(int, int, char))
{
    int l,n, m;
    u32 ttf_char;
    u8 *ustring = (u8 *) string;

    int lenx = 0;

    while(*ustring) {

        if(posy >= Win_H_ttf) break;

        if(*ustring == ' ') {posx += sw>>1; ustring++; continue;}

        if(*ustring & 128) {
            m = 1;

            if((*ustring & 0xf8)==0xf0) { // 4 bytes
                ttf_char = (u32) (*(ustring++) & 3);
                m = 3;
            } else if((*ustring & 0xE0)==0xE0) { // 3 bytes
                ttf_char = (u32) (*(ustring++) & 0xf);
                m = 2;
            } else if((*ustring & 0xE0)==0xC0) { // 2 bytes
                ttf_char = (u32) (*(ustring++) & 0x1f);
                m = 1;
            } else {ustring++;continue;} // error!

             for(n = 0; n < m; n++) {
                if(!*ustring) break; // error!
                    if((*ustring & 0xc0) != 0x80) break; // error!
                    ttf_char = (ttf_char <<6) |((u32) (*(ustring++) & 63));
             }
           
            if((n != m) && !*ustring) break;
        
        } else ttf_char = (u32) *(ustring++);


        if(Win_flag & WIN_SKIP_LF) {
            if(ttf_char == '\r' || ttf_char == '\n') ttf_char=' ';
        } else {
            if(Win_flag & WIN_DOUBLE_LF) {
                if(ttf_char == '\r') {if(posx > lenx) lenx = posx; posx = 0;continue;}
                if(ttf_char == '\n') {posy += sh;continue;}
            } else {
                if(ttf_char == '\n') {if(posx > lenx) lenx = posx; posx = 0;posy += sh;continue;}
            }
        }

        if ((ttf_char < 32) && DrawIcon_cb) {
            flush_glyphs();
            int resx = DrawIcon_cb(posx, posy, (char) ttf_char);
            if (resx > 0) {
                posx += resx;
                continue;
            }
            else 
                ttf_char='?';
        }

        // search ttf_char
        if(ttf_char < 128) n= ttf_char;
        else {
            m= 0;
            int rel=0;
            
            for(n= 128; n < MAX_CHARS; n++) {
                if(!(ttf_font_datas[n].flags & 1)) m= n;
                
                if((ttf_font_datas[n].flags & 3)==1) {
                    int trel= r_use - ttf_font_datas[n].r_use;
                    if(m==0) {m= n;rel = trel;}
                    else if(rel > trel) {m= n;rel = trel;}

                }
                if(ttf_font_datas[n].ttf == ttf_char) break;
            }

            if(m==0) m = 128;

        }

        if(n >= MAX_CHARS) {ttf_font_datas[m].flags = 0; l= m;} else l=n;

        // building the character
        if(!(ttf_font_datas[l].flags & 1)) {
            // no font has it: show '?' (kept in the cache under the character)
            if(!build_glyph(&ttf_font_datas[l], l, ttf_char) && !build_glyph(&ttf_font_datas[l], l, '?'))
                continue;

            ttf_font_datas[l].ttf = ttf_char;
        }

        // displaying the character
        ttf_font_datas[l].flags |= 2; // in use
        ttf_font_datas[l].r_use = r_use;

        if((Win_flag & WIN_AUTO_LF) && (posx + (ttf_font_datas[l].width * sw / TEX_SZ) + 1) > Win_W_ttf) {
            posx = 0;
            posy += sh;
        }

        u32 ccolor = color;
        u32 cx =(ttf_font_datas[l].width * sw / TEX_SZ) + 1;

        // skip if out of window
        if((posx + cx) > Win_W_ttf || (posy + sh) > Win_H_ttf ) ccolor = 0;

        if(ccolor) {
            float gx = (float) (Win_X_ttf + posx);
            float gy = (float) (Win_Y_ttf + posy) + ((float) ttf_font_datas[l].y_start * sh) * 0.03125f;

            if (bkcolor != 0) {
                flush_glyphs();
                DrawBox_ttf(gx, gy, Z_ttf, (float) sw, (float) sh, bkcolor);
            }

            if (l < 128)
                queue_glyph(l, gx, gy, (float) sw, (float) sh, color);
            else {
                flush_glyphs();
                DrawTextBox_ttf(ttf_font_datas[l].text, gx, gy, Z_ttf, (float) sw, (float) sh, color, 0.99f, 0.99f);
            }
        }

        posx+= cx;
    }

    flush_glyphs();
    Y_ttf = (float) posy + sh;

    if(posx < lenx) posx = lenx;
    return posx;
}

int width_ttf_string(const char *string, int sw, int sh)
{
    return (display_ttf_string(0, 0, string, 0, 0, sw, sh, &skip_icon));
}
