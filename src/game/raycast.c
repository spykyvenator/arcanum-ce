#include "game/raycast.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>


#include "game/a_name.h"
#include "game/light.h"
#include "game/location.h"
#include "game/obj.h"
#include "game/player.h"
#include "game/roof.h"
#include "game/sector.h"
#include "game/tile.h"
#include "game/timeevent.h"

#define RAYCAST_PI 3.14159265358979323846
#define RAYCAST_FOV (66.0 * RAYCAST_PI / 180.0)
#define RAYCAST_MAX_DIST 64.0
// CE: Internal render scale divisor (upscaled on present).
#define RAYCAST_RENDER_SCALE 1
#define RAYCAST_MAX_STEPS 128
#define RAYCAST_TRANSPARENT_COLOR tig_color_make(255, 0, 255)
#define RAYCAST_TEXTURE_CACHE_SIZE 512
// The isometric projection shears wall faces vertically per unit of
// horizontal run; wall textures are sampled with the inverse shear so they
// appear rectangular. The effective value in texture space is 0.125 (the
// wall art frames are wider than one tile).
#define RAYCAST_ISO_SHEAR 0.125

#define RAYCAST_TILE_NONE TIG_ART_ID_INVALID
#define RAYCAST_TILE_NO_TEXTURE ((tig_art_id_t)0xFFFFFFFEu)

// CE: The wall/floor grids cover a fixed window around the camera instead
// of the whole map (location limits can be huge), so they stay small and
// raycasting never locks sectors per ray step.
#define RAYCAST_GRID_RADIUS 80
#define RAYCAST_GRID_SIZE (2 * RAYCAST_GRID_RADIUS)

// CE: NPCs found in the grid window, rendered as billboards in raycast_draw.
#define RAYCAST_MAX_CRITTERS 64
static int64_t raycast_critters[RAYCAST_MAX_CRITTERS];
static int raycast_critter_count;

// CE: Lights found in the grid window, applied as per-tile lighting in
// raycast_draw. Positions are in location units (1/64 tile), like the camera.
#define RAYCAST_MAX_LIGHTS 64
static double raycast_light_x[RAYCAST_MAX_LIGHTS];
static double raycast_light_y[RAYCAST_MAX_LIGHTS];
static double raycast_light_radius[RAYCAST_MAX_LIGHTS];
static double raycast_light_r[RAYCAST_MAX_LIGHTS];
static double raycast_light_g[RAYCAST_MAX_LIGHTS];
static double raycast_light_b[RAYCAST_MAX_LIGHTS];
static int raycast_light_count;

// CE: Height of a wall texture frame, used to scale NPC billboards to their
// real in-game height relative to a wall.
static double raycast_wall_tex_height;

// CE: Per-cell light color grid, computed when the grids are (re)built so the
// render passes can look lighting up in O(1) instead of scanning all lights.
static float raycast_light_grid_r[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];
static float raycast_light_grid_g[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];
static float raycast_light_grid_b[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];

typedef struct RaycastTextureCacheEntry {
    tig_art_id_t art_id;
    TigVideoBuffer* video_buffer;
} RaycastTextureCacheEntry;

static TigVideoBuffer* raycast_frame_buffer;
static int raycast_frame_buffer_width = -1;
static int raycast_frame_buffer_height = -1;

// CE: Half-resolution buffer the scene is raycast into, upscaled into
// raycast_frame_buffer on present.
static TigVideoBuffer* raycast_small_buffer;
static int raycast_small_buffer_width = -1;
static int raycast_small_buffer_height = -1;

static RaycastTextureCacheEntry raycast_texture_cache[RAYCAST_TEXTURE_CACHE_SIZE];
static int raycast_texture_cache_next;
static int raycast_texture_locked_slot = -1;

// CE: Per-tile grids built once per frame so that raycasting does not lock
// sectors per ray step (which thrashes the sector cache).
static tig_art_id_t raycast_wall_grid[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];
static tig_art_id_t raycast_floor_grid[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];
static tig_art_id_t raycast_roof_grid[RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE];
static int raycast_grid_origin_x;
static int raycast_grid_origin_y;

static tig_art_id_t raycast_grid_wall_at(int tile_x, int tile_y)
{
    int gx = tile_x - raycast_grid_origin_x;
    int gy = tile_y - raycast_grid_origin_y;
    if (gx < 0 || gx >= RAYCAST_GRID_SIZE || gy < 0 || gy >= RAYCAST_GRID_SIZE) {
        return RAYCAST_TILE_NO_TEXTURE;
    }
    return raycast_wall_grid[gy * RAYCAST_GRID_SIZE + gx];
}

static tig_art_id_t raycast_grid_floor_at(int tile_x, int tile_y)
{
    int gx = tile_x - raycast_grid_origin_x;
    int gy = tile_y - raycast_grid_origin_y;
    if (gx < 0 || gx >= RAYCAST_GRID_SIZE || gy < 0 || gy >= RAYCAST_GRID_SIZE) {
        return RAYCAST_TILE_NONE;
    }
    return raycast_floor_grid[gy * RAYCAST_GRID_SIZE + gx];
}

static tig_art_id_t raycast_grid_roof_at(int tile_x, int tile_y)
{
    int gx = tile_x - raycast_grid_origin_x;
    int gy = tile_y - raycast_grid_origin_y;
    if (gx < 0 || gx >= RAYCAST_GRID_SIZE || gy < 0 || gy >= RAYCAST_GRID_SIZE) {
        return RAYCAST_TILE_NONE;
    }
    return raycast_roof_grid[gy * RAYCAST_GRID_SIZE + gx];
}

// CE: Computes the light color at a world position (location units) the same
// way the iso engine does: ambient indoor/outdoor color plus every nearby
// light with linear falloff over its radius. Outputs are 0..255 floats.
static void raycast_light_at(double ux, double uy, double* out_r, double* out_g, double* out_b)
{
    tig_color_t ambient;
    double r;
    double g;
    double b;
    int i;

    if (tig_art_tile_id_type_get(tile_art_id_at(LOCATION_MAKE((int64_t)ux, (int64_t)uy)))) {
        ambient = light_get_outdoor_color();
    } else {
        ambient = light_get_indoor_color();
    }

    r = tig_color_get_red(ambient);
    g = tig_color_get_green(ambient);
    b = tig_color_get_blue(ambient);

    for (i = 0; i < raycast_light_count; i++) {
        double dx = raycast_light_x[i] - ux;
        double dy = raycast_light_y[i] - uy;
        double dist2 = dx * dx + dy * dy;
        double radius2 = raycast_light_radius[i] * raycast_light_radius[i];
        if (dist2 < radius2) {
            // CE: Quadratic falloff - avoids a sqrt per light per tile.
            double f = (radius2 - dist2) / radius2;
            r += raycast_light_r[i] * f;
            g += raycast_light_g[i] * f;
            b += raycast_light_b[i] * f;
        }
    }

    if (r > 255.0) r = 255.0;
    if (g > 255.0) g = 255.0;
    if (b > 255.0) b = 255.0;
    *out_r = r;
    *out_g = g;
    *out_b = b;
}

// CE: Multiplies a pixel color by a light color (0..255 floats).
static uint32_t raycast_apply_light(uint32_t color, double lr, double lg, double lb)
{
    int r = (int)(tig_color_get_red(color) * lr / 255.0);
    int g = (int)(tig_color_get_green(color) * lg / 255.0);
    int b = (int)(tig_color_get_blue(color) * lb / 255.0);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return tig_color_make(r, g, b);
}

// Builds the wall and floor grids for sectors around the camera. Each
// sector is locked exactly once.
static void raycast_build_grids(int64_t cam_loc)
{
    int64_t limit_x;
    int64_t limit_y;
    int cam_x;
    int cam_y;
    int min_sec_x;
    int min_sec_y;
    int max_sec_x;
    int max_sec_y;
    int sec_x;
    int sec_y;

    location_limits_get(&limit_x, &limit_y);

    cam_x = (int)location_get_x(cam_loc);
    cam_y = (int)location_get_y(cam_loc);
    raycast_grid_origin_x = cam_x - RAYCAST_GRID_RADIUS;
    raycast_grid_origin_y = cam_y - RAYCAST_GRID_RADIUS;

    for (int i = 0; i < RAYCAST_GRID_SIZE * RAYCAST_GRID_SIZE; i++) {
        raycast_wall_grid[i] = RAYCAST_TILE_NONE;
        raycast_floor_grid[i] = RAYCAST_TILE_NONE;
        raycast_roof_grid[i] = RAYCAST_TILE_NONE;
    }
    raycast_critter_count = 0;
    raycast_light_count = 0;
    raycast_wall_tex_height = 0.0;

    min_sec_x = (raycast_grid_origin_x >> 6) << 6;
    min_sec_y = (raycast_grid_origin_y >> 6) << 6;
    max_sec_x = ((raycast_grid_origin_x + RAYCAST_GRID_SIZE) >> 6) << 6;
    max_sec_y = ((raycast_grid_origin_y + RAYCAST_GRID_SIZE) >> 6) << 6;

    for (sec_y = min_sec_y; sec_y <= max_sec_y; sec_y += 64) {
        for (sec_x = min_sec_x; sec_x <= max_sec_x; sec_x += 64) {
            int64_t sec = sector_id_from_loc(location_make(sec_x, sec_y));
            Sector* sector;
            if (sector_is_blocked(sec)) {
                for (int ty = 0; ty < 64; ty++) {
                    for (int tx = 0; tx < 64; tx++) {
                        int gx = sec_x + tx - raycast_grid_origin_x;
                        int gy = sec_y + ty - raycast_grid_origin_y;
                        if (gx >= 0 && gx < RAYCAST_GRID_SIZE && gy >= 0 && gy < RAYCAST_GRID_SIZE) {
                            raycast_wall_grid[gy * RAYCAST_GRID_SIZE + gx] = RAYCAST_TILE_NO_TEXTURE;
                        }
                    }
                }
                continue;
            }
            if (!sector_lock(sec, &sector)) {
                continue;
            }
            // CE: Collect lights in the window for per-tile lighting.
            {
                SectorBlockListNode* light_node = sector->lights.head;
                while (light_node != NULL && raycast_light_count < RAYCAST_MAX_LIGHTS) {
                    Light* light = (Light*)light_node->data;
                    if ((light->flags & LF_OFF) == 0) {
                        TigArtFrameData frame_data;
                        double radius = 64.0;
                        if (tig_art_frame_data(light->art_id, &frame_data) == TIG_OK && frame_data.width > 0) {
                            // Light art is authored in iso screen pixels
                            // (2 px per location unit horizontally).
                            radius = frame_data.width / 4.0;
                            if (radius < 8.0) {
                                radius = 8.0;
                            }
                        }
                        raycast_light_x[raycast_light_count] = (double)location_get_x(light->loc) + light->offset_x / 2.0;
                        raycast_light_y[raycast_light_count] = (double)location_get_y(light->loc) + (double)light->offset_y;
                        raycast_light_radius[raycast_light_count] = radius;
                        raycast_light_r[raycast_light_count] = tig_color_get_red(light->tint_color);
                        raycast_light_g[raycast_light_count] = tig_color_get_green(light->tint_color);
                        raycast_light_b[raycast_light_count] = tig_color_get_blue(light->tint_color);
                        raycast_light_count++;
                    }
                    light_node = light_node->next;
                }
            }
            for (int t = 0; t < 4096; t++) {
                int gx = sec_x + (t & 0x3F) - raycast_grid_origin_x;
                int gy = sec_y + (t >> 6) - raycast_grid_origin_y;
                if (gx < 0 || gx >= RAYCAST_GRID_SIZE || gy < 0 || gy >= RAYCAST_GRID_SIZE) {
                    continue;
                }
                int idx = gy * RAYCAST_GRID_SIZE + gx;
                raycast_floor_grid[idx] = sector->tiles.art_ids[t];
                // Roof pieces cover 4x4 tiles; index mirrors roof_id_from_tile_id.
                raycast_roof_grid[idx] = sector->roofs.art_ids[((t >> 2) & 0xF) + ((t >> 8) << 4)];

                // CE: A tile is solid when the sector block mask says so or
                // an object on it blocks movement (walls, but also benches
                // and other scenery). The texture is the wall object's art,
                // else the blocking object's art, else the tile's own art.
                bool blocked = (sector->blocks.mask[t / 32] & (1u << (t % 32))) != 0;
                tig_art_id_t obj_art_id = RAYCAST_TILE_NONE;
                ObjectNode* node = sector->objects.heads[t];
                while (node != NULL) {
                    int obj_type = obj_field_int32_get(node->obj, OBJ_F_TYPE);
                    tig_art_id_t art_id = obj_field_int32_get(node->obj, OBJ_F_CURRENT_AID);
                    if (art_id == TIG_ART_ID_INVALID) {
                        art_id = obj_field_int32_get(node->obj, OBJ_F_AID);
                    }
                    // CE: Collect NPCs for billboard rendering in the 3D view.
                    if (obj_type == OBJ_TYPE_NPC && raycast_critter_count < RAYCAST_MAX_CRITTERS) {
                        raycast_critters[raycast_critter_count++] = node->obj;
                    }
                    if (obj_type == OBJ_TYPE_WALL) {
                        raycast_wall_grid[idx] = art_id;
                        // CE: Remember a wall frame's height to scale NPC
                        // billboards to their real in-game height.
                        if (raycast_wall_tex_height == 0.0 && art_id != TIG_ART_ID_INVALID) {
                            TigArtFrameData wall_frame;
                            if (tig_art_frame_data(art_id, &wall_frame) == TIG_OK && wall_frame.height > 0) {
                                raycast_wall_tex_height = wall_frame.height;
                            }
                        }
                        blocked = true;
                        break;
                    }
                    if (obj_field_int32_get(node->obj, OBJ_F_BLOCKING_MASK) != 0) {
                        blocked = true;
                        if (obj_art_id == RAYCAST_TILE_NONE && art_id != TIG_ART_ID_INVALID) {
                            obj_art_id = art_id;
                        }
                    }
                    node = node->next;
                }
                if (blocked && raycast_wall_grid[idx] == RAYCAST_TILE_NONE) {
                    tig_art_id_t tile_art = sector->tiles.art_ids[t];
                    if (obj_art_id != RAYCAST_TILE_NONE) {
                        raycast_wall_grid[idx] = obj_art_id;
                    } else if (tile_art != TIG_ART_ID_INVALID
                        && tig_art_type(tile_art) == TIG_ART_TYPE_FACADE) {
                        // CE: Facades are vertical surfaces - render as walls.
                        raycast_wall_grid[idx] = tile_art;
                    } else if (tile_art != TIG_ART_ID_INVALID
                        && tig_art_type(tile_art) == TIG_ART_TYPE_TILE
                        && a_name_tile_is_blocking(tile_art)) {
                        // CE: Blocked floor tiles (e.g. deep water) are not
                        // walls - leave them as (lowered) floor surface.
                    } else if (tile_art != TIG_ART_ID_INVALID) {
                        raycast_wall_grid[idx] = tile_art;
                    } else {
                        raycast_wall_grid[idx] = RAYCAST_TILE_NO_TEXTURE;
                    }
                }
            }
            sector_unlock(sec);
        }
    }

    // CE: Precompute per-cell light colors once per grid build.
    for (int gy = 0; gy < RAYCAST_GRID_SIZE; gy++) {
        for (int gx = 0; gx < RAYCAST_GRID_SIZE; gx++) {
            double lr;
            double lg;
            double lb;
            raycast_light_at(raycast_grid_origin_x + gx + 0.5, raycast_grid_origin_y + gy + 0.5, &lr, &lg, &lb);
            int idx = gy * RAYCAST_GRID_SIZE + gx;
            raycast_light_grid_r[idx] = (float)lr;
            raycast_light_grid_g[idx] = (float)lg;
            raycast_light_grid_b[idx] = (float)lb;
        }
    }
}

// CE: Light color lookup in the precomputed grid (falls back to direct
// computation outside the grid window).
static void raycast_light_lookup(double ux, double uy, double* out_r, double* out_g, double* out_b)
{
    int gx = (int)floor(ux) - raycast_grid_origin_x;
    int gy = (int)floor(uy) - raycast_grid_origin_y;
    if (gx >= 0 && gx < RAYCAST_GRID_SIZE && gy >= 0 && gy < RAYCAST_GRID_SIZE) {
        int idx = gy * RAYCAST_GRID_SIZE + gx;
        *out_r = raycast_light_grid_r[idx];
        *out_g = raycast_light_grid_g[idx];
        *out_b = raycast_light_grid_b[idx];
    } else {
        raycast_light_at(ux, uy, out_r, out_g, out_b);
    }
}

// Bilinearly samples the texture buffer at fractional texel coordinates.
// Transparent (color-keyed) texels get zero weight.
static uint32_t raycast_sample_bilinear(const TigVideoBufferData* tex, double fx, double fy, bool* transparent_ptr)
{
    int x0;
    int y0;
    int x1;
    int y1;
    double ax;
    double ay;
    uint32_t c00;
    uint32_t c10;
    uint32_t c01;
    uint32_t c11;
    double w00;
    double w10;
    double w01;
    double w11;
    double weight;
    double red;
    double green;
    double blue;
    const uint32_t* texels = (const uint32_t*)tex->pixels;
    int pitch_px = tex->pitch / 4;

    if (fx < 0.0) {
        fx = 0.0;
    }
    if (fy < 0.0) {
        fy = 0.0;
    }
    if (fx >= tex->width) {
        fx = tex->width - 0.001;
    }
    if (fy >= tex->height) {
        fy = tex->height - 0.001;
    }
    x0 = (int)floor(fx);
    y0 = (int)floor(fy);
    x1 = x0 + 1 < tex->width ? x0 + 1 : x0;
    y1 = y0 + 1 < tex->height ? y0 + 1 : y0;
    ax = fx - x0;
    ay = fy - y0;

    c00 = texels[y0 * pitch_px + x0];
    c10 = texels[y0 * pitch_px + x1];
    c01 = texels[y1 * pitch_px + x0];
    c11 = texels[y1 * pitch_px + x1];

    w00 = (c00 == RAYCAST_TRANSPARENT_COLOR ? 0.0 : 1.0) * (1.0 - ax) * (1.0 - ay);
    w10 = (c10 == RAYCAST_TRANSPARENT_COLOR ? 0.0 : 1.0) * ax * (1.0 - ay);
    w01 = (c01 == RAYCAST_TRANSPARENT_COLOR ? 0.0 : 1.0) * (1.0 - ax) * ay;
    w11 = (c11 == RAYCAST_TRANSPARENT_COLOR ? 0.0 : 1.0) * ax * ay;
    weight = w00 + w10 + w01 + w11;
    if (weight < 1e-6) {
        *transparent_ptr = true;
        return 0;
    }

    red = w00 * tig_color_get_red(c00) + w10 * tig_color_get_red(c10)
        + w01 * tig_color_get_red(c01) + w11 * tig_color_get_red(c11);
    green = w00 * tig_color_get_green(c00) + w10 * tig_color_get_green(c10)
        + w01 * tig_color_get_green(c01) + w11 * tig_color_get_green(c11);
    blue = w00 * tig_color_get_blue(c00) + w10 * tig_color_get_blue(c10)
        + w01 * tig_color_get_blue(c01) + w11 * tig_color_get_blue(c11);

    *transparent_ptr = false;
    return tig_color_make((int)(red / weight), (int)(green / weight), (int)(blue / weight));
}

// CE: Fast floor for doubles (avoids libm floor() in per-pixel loops).
static inline int raycast_floor_i(double v)
{
    int i = (int)v;
    return (double)i > v ? i - 1 : i;
}

// CE: Nearest-neighbor sample, much cheaper than bilinear; used for the
// high-pixel-count floor/ceiling passes.
static uint32_t raycast_sample_nearest(const TigVideoBufferData* tex, double fx, double fy, bool* transparent_ptr)
{
    int x;
    int y;
    uint32_t c;
    if (fx < 0.0) fx = 0.0;
    if (fy < 0.0) fy = 0.0;
    x = (int)(fx >= tex->width ? tex->width - 1 : fx);
    y = (int)(fy >= tex->height ? tex->height - 1 : fy);
    c = ((const uint32_t*)tex->pixels)[y * (tex->pitch / 4) + x];
    *transparent_ptr = c == RAYCAST_TRANSPARENT_COLOR;
    return c;
}

// Converts an isometric tile diamond frame into a square top-down texture
// by inverse-mapping the iso projection (sx = w/2 + w/2*(v-u), sy = h/2*(u+v)).
static TigVideoBuffer* raycast_convert_tile_to_square(TigVideoBuffer* raw)
{
    TigVideoBufferData raw_data;
    TigVideoBufferData out_data;
    TigVideoBufferCreateInfo create_info;
    TigVideoBuffer* out;
    int side;
    int x;
    int y;

    tig_video_buffer_lock(raw);
    tig_video_buffer_data(raw, &raw_data);
    side = raw_data.height;

    create_info.flags = 0;
    create_info.width = side;
    create_info.height = side;
    create_info.background_color = RAYCAST_TRANSPARENT_COLOR;
    create_info.color_key = RAYCAST_TRANSPARENT_COLOR;
    if (tig_video_buffer_create(&create_info, &out) != TIG_OK) {
        tig_video_buffer_unlock(raw);
        return NULL;
    }

    tig_video_buffer_lock(out);
    tig_video_buffer_data(out, &out_data);

    for (y = 0; y < side; y++) {
        for (x = 0; x < side; x++) {
            double u = (x + 0.5) / side;
            double v = (y + 0.5) / side;
            double sx = raw_data.width * (0.5 + 0.5 * (v - u));
            double sy = raw_data.height * 0.5 * (u + v);
            bool transparent;
            uint32_t color = raycast_sample_bilinear(&raw_data, sx, sy, &transparent);
            if (transparent) {
                color = RAYCAST_TRANSPARENT_COLOR;
            }
            ((uint32_t*)out_data.pixels)[y * (out_data.pitch / 4) + x] = color;
        }
    }

    tig_video_buffer_unlock(out);
    tig_video_buffer_unlock(raw);
    tig_video_buffer_destroy(raw);
    return out;
}

// Renders the given art frame into a cached texture buffer and locks it.
// Tile art is converted to a square top-down texture first. Returns false
// if the art is not available.
static bool raycast_texture_lock(tig_art_id_t art_id, TigVideoBufferData* data)
{
    TigArtFrameData frame_data;
    TigVideoBufferCreateInfo create_info;
    TigArtBlitInfo blit_info;
    TigRect rect;
    int slot;
    int i;

    if (art_id == TIG_ART_ID_INVALID || art_id == RAYCAST_TILE_NO_TEXTURE) {
        return false;
    }

    // CE: Fast path - the currently locked slot hits most of the time because
    // runs of pixels share the same art; check it before scanning the cache.
    if (raycast_texture_locked_slot >= 0
        && raycast_texture_cache[raycast_texture_locked_slot].video_buffer != NULL
        && raycast_texture_cache[raycast_texture_locked_slot].art_id == art_id) {
        tig_video_buffer_lock(raycast_texture_cache[raycast_texture_locked_slot].video_buffer);
        tig_video_buffer_data(raycast_texture_cache[raycast_texture_locked_slot].video_buffer, data);
        return true;
    }

    for (i = 0; i < RAYCAST_TEXTURE_CACHE_SIZE; i++) {
        if (raycast_texture_cache[i].video_buffer != NULL
            && raycast_texture_cache[i].art_id == art_id) {
            tig_video_buffer_lock(raycast_texture_cache[i].video_buffer);
            tig_video_buffer_data(raycast_texture_cache[i].video_buffer, data);
            raycast_texture_locked_slot = i;
            return true;
        }
    }

    if (tig_art_frame_data(art_id, &frame_data) != TIG_OK) {
        return false;
    }

    slot = raycast_texture_cache_next;
    raycast_texture_cache_next = (raycast_texture_cache_next + 1) % RAYCAST_TEXTURE_CACHE_SIZE;

    if (raycast_texture_cache[slot].video_buffer != NULL) {
        tig_video_buffer_destroy(raycast_texture_cache[slot].video_buffer);
        raycast_texture_cache[slot].video_buffer = NULL;
    }

    create_info.flags = 0;
    create_info.width = frame_data.width;
    create_info.height = frame_data.height;
    create_info.background_color = RAYCAST_TRANSPARENT_COLOR;
    create_info.color_key = RAYCAST_TRANSPARENT_COLOR;
    if (tig_video_buffer_create(&create_info, &raycast_texture_cache[slot].video_buffer) != TIG_OK) {
        raycast_texture_cache[slot].video_buffer = NULL;
        return false;
    }

    rect.x = 0;
    rect.y = 0;
    rect.width = frame_data.width;
    rect.height = frame_data.height;

    blit_info.flags = TIG_ART_BLT_PALETTE_ORIGINAL;
    blit_info.art_id = art_id;
    blit_info.src_rect = &rect;
    blit_info.dst_video_buffer = raycast_texture_cache[slot].video_buffer;
    blit_info.dst_rect = &rect;
    tig_art_blit(&blit_info);

    if (tig_art_type(art_id) == TIG_ART_TYPE_TILE || tig_art_type(art_id) == TIG_ART_TYPE_ROOF) {
        TigVideoBuffer* converted = raycast_convert_tile_to_square(raycast_texture_cache[slot].video_buffer);
        if (converted != NULL) {
            raycast_texture_cache[slot].video_buffer = converted;
        }
    }

    tig_video_buffer_lock(raycast_texture_cache[slot].video_buffer);
    tig_video_buffer_data(raycast_texture_cache[slot].video_buffer, data);
    raycast_texture_cache[slot].art_id = art_id;
    raycast_texture_locked_slot = slot;
    return true;
}

static void raycast_texture_unlock(void)
{
    if (raycast_texture_locked_slot != -1
        && raycast_texture_cache[raycast_texture_locked_slot].video_buffer != NULL) {
        tig_video_buffer_unlock(raycast_texture_cache[raycast_texture_locked_slot].video_buffer);
    }
    raycast_texture_locked_slot = -1;
}

// Returns a blue sky tint based on the time of day, or a dark ceiling color
// when the camera is under a roof.
static tig_color_t raycast_sky_color(int64_t cam_loc, int y, int horizon)
{
    int hour;
    double daylight;
    int red;
    int green;
    int blue;
    double fade;

    if (roof_is_faded(cam_loc)) {
        // Indoor ceiling.
        fade = 1.0 - 0.5 * (double)y / horizon;
        return tig_color_make((int)(40 * fade), (int)(32 * fade), (int)(26 * fade));
    }

    hour = datetime_current_hour();
    if (hour >= 6 && hour < 18) {
        daylight = sin(RAYCAST_PI * (hour - 6) / 12.0);
    } else {
        daylight = 0.0;
    }

    red = (int)(10 + (110 - 10) * daylight);
    green = (int)(14 + (160 - 14) * daylight);
    blue = (int)(40 + (235 - 40) * daylight);

    fade = 1.0 - 0.3 * (double)y / horizon;
    return tig_color_make((int)(red * fade), (int)(green * fade), (int)(blue * fade));
}

void raycast_draw(GameDrawInfo* draw_info)
{
    // CE: Change detection - like the iso view's dirty-rect tracking, skip
    // the whole raycast when nothing moved since the last frame (camera,
    // critters, lights, grid rebuilds). Re-render at least every 30 frames so
    // animated lights/sky still update.
    static int last_cam_x = 0x7FFFFFFF;
    static int last_cam_y = 0x7FFFFFFF;
    static int last_rot = -1;
    static int last_light_count = -1;
    static int last_critter_count = -1;
    static int64_t last_critter_checksum;
    static int idle_frames;
    static TigVideoBuffer* last_present_buffer;

    int64_t pc_obj = player_get_local_pc_obj();
    if (pc_obj == OBJ_HANDLE_NULL) {
        return;
    }
    int64_t early_loc = obj_field_int64_get(pc_obj, OBJ_F_LOCATION);
    int cam_ix = (int)location_get_x(early_loc);
    int cam_iy = (int)location_get_y(early_loc);
    int early_rot = tig_art_id_rotation_get(obj_field_int32_get(pc_obj, OBJ_F_CURRENT_AID));
    int64_t checksum = 0;
    for (int ci = 0; ci < raycast_critter_count; ci++) {
        checksum += obj_field_int64_get(raycast_critters[ci], OBJ_F_LOCATION);
    }
    bool changed = cam_ix != last_cam_x || cam_iy != last_cam_y || early_rot != last_rot
        || raycast_light_count != last_light_count
        || raycast_critter_count != last_critter_count
        || checksum != last_critter_checksum
        || idle_frames >= 30;
    if (!changed && last_present_buffer != NULL && draw_info->screen_rect != NULL) {
        TigRect src = { 0, 0, draw_info->screen_rect->width, draw_info->screen_rect->height };
        TigRect dst = *draw_info->screen_rect;
        tig_window_copy_from_vbuffer(draw_info->window_handle, &dst, last_present_buffer, &src);
        return;
    }
    last_cam_x = cam_ix;
    last_cam_y = cam_iy;
    last_rot = early_rot;
    last_light_count = raycast_light_count;
    last_critter_count = raycast_critter_count;
    last_critter_checksum = checksum;
    idle_frames = changed ? 0 : idle_frames + 1;

    int64_t loc;
    int64_t loc_x;
    int64_t loc_y;
    int rot;
    double cam_x;
    double cam_y;
    double cam_angle;
    double cam_dir_x;
    double cam_dir_y;
    TigRect* screen_rect;
    int full_width;
    int full_height;
    int width;
    int height;
    int horizon;
    double focal;
    TigVideoBufferCreateInfo create_info;
    TigVideoBufferData fb_data;
    uint32_t* pixels;
    int pitch_px;
    TigRect src_rect;
    TigRect dst_rect;
    int64_t limit_x;
    int64_t limit_y;
    double* ray_cos;
    double* ray_sin;
    double* zbuffer;
    int col;
    int y;
    int i;

    pc_obj = player_get_local_pc_obj();
    if (pc_obj == OBJ_HANDLE_NULL) {
        return;
    }

    screen_rect = draw_info->screen_rect;
    full_width = screen_rect->width;
    full_height = screen_rect->height;
    if (full_width <= 0 || full_height <= 0) {
        return;
    }

    // CE: Raycast at half resolution, then upscale 2x with the horizontal
    // flip into the full-size frame buffer. 4x fewer raycast pixels per
    // frame, which matters a lot for the per-pixel software renderer.
    width = full_width / RAYCAST_RENDER_SCALE;
    height = full_height / RAYCAST_RENDER_SCALE;
    if (width < 16 || height < 16) {
        return;
    }

    loc = obj_field_int64_get(pc_obj, OBJ_F_LOCATION);
    // CE: The camera works in tile coordinates; location_xy() would return
    // screen coordinates instead.
    loc_x = location_get_x(loc);
    loc_y = location_get_y(loc);
    cam_x = (double)loc_x + 0.5;
    cam_y = (double)loc_y + 0.5;

    rot = tig_art_id_rotation_get(obj_field_int32_get(pc_obj, OBJ_F_CURRENT_AID));
    if (rot < 0 || rot > 7) {
        rot = 0;
    }
    // Rotation 5 faces positive X; each step is 45 degrees counter-clockwise
    // in tile space (Y grows downwards).
    cam_angle = (5 - rot) * (RAYCAST_PI / 4.0);

    location_limits_get(&limit_x, &limit_y);
    // CE: The sector walk in raycast_build_grids is expensive (sector cache
    // thrashing), so only rebuild when the camera has moved a few cells or
    // periodically to refresh moving critters/lights.
    {
        static int last_cam_x = 0x7FFFFFFF;
        static int last_cam_y = 0x7FFFFFFF;
        static int frames_since_build = 1000;
        int cam_ix = (int)location_get_x(loc);
        int cam_iy = (int)location_get_y(loc);
        if (frames_since_build >= 15
            || abs(cam_ix - last_cam_x) >= 4
            || abs(cam_iy - last_cam_y) >= 4) {
            raycast_build_grids(loc);
            last_cam_x = cam_ix;
            last_cam_y = cam_iy;
            frames_since_build = 0;
        } else {
            frames_since_build++;
        }
    }

    if (raycast_frame_buffer == NULL
        || full_width != raycast_frame_buffer_width
        || full_height != raycast_frame_buffer_height) {
        if (raycast_frame_buffer != NULL) {
            tig_video_buffer_destroy(raycast_frame_buffer);
            raycast_frame_buffer = NULL;
        }
        create_info.flags = 0;
        create_info.width = full_width;
        create_info.height = full_height;
        create_info.background_color = 0;
        create_info.color_key = 0;
        if (tig_video_buffer_create(&create_info, &raycast_frame_buffer) != TIG_OK) {
            raycast_frame_buffer = NULL;
            return;
        }
        raycast_frame_buffer_width = full_width;
        raycast_frame_buffer_height = full_height;
    }

    if (raycast_small_buffer == NULL
        || width != raycast_small_buffer_width
        || height != raycast_small_buffer_height) {
        if (raycast_small_buffer != NULL) {
            tig_video_buffer_destroy(raycast_small_buffer);
            raycast_small_buffer = NULL;
        }
        create_info.flags = 0;
        create_info.width = width;
        create_info.height = height;
        create_info.background_color = 0;
        create_info.color_key = 0;
        if (tig_video_buffer_create(&create_info, &raycast_small_buffer) != TIG_OK) {
            raycast_small_buffer = NULL;
            return;
        }
        raycast_small_buffer_width = width;
        raycast_small_buffer_height = height;
    }

    tig_video_buffer_lock(raycast_small_buffer);
    tig_video_buffer_data(raycast_small_buffer, &fb_data);
    if (fb_data.bpp != 32) {
        tig_video_buffer_unlock(raycast_small_buffer);
        return;
    }
    pixels = (uint32_t*)fb_data.pixels;
    pitch_px = fb_data.pitch / 4;

    horizon = height / 2;
    focal = (width / 2.0) / tan(RAYCAST_FOV / 2.0);

    ray_cos = (double*)malloc(sizeof(double) * width);
    ray_sin = (double*)malloc(sizeof(double) * width);
    zbuffer = (double*)malloc(sizeof(double) * width);
    if (ray_cos == NULL || ray_sin == NULL || zbuffer == NULL) {
        free(ray_cos);
        free(ray_sin);
        free(zbuffer);
        tig_video_buffer_unlock(raycast_frame_buffer);
        return;
    }
    cam_dir_x = cos(cam_angle);
    cam_dir_y = sin(cam_angle);
    for (col = 0; col < width; col++) {
        double ray_angle = cam_angle + atan((col - width / 2.0) / focal);
        ray_cos[col] = cos(ray_angle);
        ray_sin[col] = sin(ray_angle);
    }

    // CE: temp per-pass profiling
    // Ceiling: perspective-cast roof plane at wall-top height where the
    // tile is covered by a roof, sky (time-of-day tint) elsewhere.
    // CE: Tight loop: per-row sky/shade, per-tile light, inline nearest
    // sampling, flipped column write.
    {
        int last_ceil_tile_x = -1;
        int last_ceil_tile_y = -1;
        tig_art_id_t last_ceil_art = TIG_ART_ID_INVALID;
        bool ceil_tex_valid = false;
        const uint32_t* ceil_texels = NULL;
        int ceil_tex_pitch = 0;
        int ceil_tex_w = 0;
        int ceil_tex_h = 0;
        int ceil_lr = 255;
        int ceil_lg = 255;
        int ceil_lb = 255;

        for (y = 0; y < horizon; y++) {
            double row_dist = (height / 2.0) / (horizon - y);
            int shade_q = (int)(256.0 / (1.0 + row_dist * 0.15));
            uint32_t sky_color = raycast_sky_color(loc, y, horizon);
            uint32_t* out_row = pixels + y * pitch_px;
            for (col = 0; col < width; col++) {
                double ceil_x = cam_x + row_dist * ray_cos[col];
                double ceil_y = cam_y + row_dist * ray_sin[col];
                int tile_x = raycast_floor_i(ceil_x);
                int tile_y = raycast_floor_i(ceil_y);
                tig_art_id_t roof_art_id = RAYCAST_TILE_NONE;
                uint32_t color;

                if (tile_x != last_ceil_tile_x || tile_y != last_ceil_tile_y) {
                    double lr, lg, lb;
                    raycast_light_lookup(ceil_x, ceil_y, &lr, &lg, &lb);
                    ceil_lr = (int)lr;
                    ceil_lg = (int)lg;
                    ceil_lb = (int)lb;
                    last_ceil_tile_x = tile_x;
                    last_ceil_tile_y = tile_y;
                }

                if (tile_x >= 0 && tile_x < limit_x && tile_y >= 0 && tile_y < limit_y) {
                    roof_art_id = raycast_grid_roof_at(tile_x, tile_y);
                }

                if (roof_art_id != last_ceil_art) {
                    if (ceil_tex_valid) {
                        raycast_texture_unlock();
                        ceil_tex_valid = false;
                        ceil_texels = NULL;
                    }
                    last_ceil_art = roof_art_id;
                    if (roof_art_id != RAYCAST_TILE_NONE && !tig_art_roof_id_fill_get(roof_art_id)) {
                        TigVideoBufferData td;
                        ceil_tex_valid = raycast_texture_lock(roof_art_id, &td);
                        if (ceil_tex_valid) {
                            ceil_texels = (const uint32_t*)td.pixels;
                            ceil_tex_pitch = td.pitch / 4;
                            ceil_tex_w = td.width;
                            ceil_tex_h = td.height;
                        } else {
                            last_ceil_art = TIG_ART_ID_INVALID;
                        }
                    }
                }

                if (ceil_tex_valid) {
                    // The roof piece covers a 4x4 tile block.
                    int tx = (((tile_x & 3) + (ceil_x - tile_x)) * ceil_tex_w) / 4.0;
                    int ty = (((tile_y & 3) + (ceil_y - tile_y)) * ceil_tex_h) / 4.0;
                    uint32_t c;
                    if (tx < 0) tx = 0;
                    if (ty < 0) ty = 0;
                    if (tx >= ceil_tex_w) tx = ceil_tex_w - 1;
                    if (ty >= ceil_tex_h) ty = ceil_tex_h - 1;
                    c = ceil_texels[ty * ceil_tex_pitch + tx];
                    if (c == RAYCAST_TRANSPARENT_COLOR) {
                        // CE: Fill the roof texture's transparent fringe
                        // with the indoor ceiling color for a clean silhouette.
                        color = tig_color_make(24, 19, 15);
                    } else {
                        int r = (tig_color_get_red(c) * shade_q * ceil_lr) >> 16;
                        int g = (tig_color_get_green(c) * shade_q * ceil_lg) >> 16;
                        int b = (tig_color_get_blue(c) * shade_q * ceil_lb) >> 16;
                        if (r > 255) r = 255;
                        if (g > 255) g = 255;
                        if (b > 255) b = 255;
                        color = tig_color_make(r, g, b);
                    }
                } else {
                    int r = (tig_color_get_red(sky_color) * ceil_lr) >> 8;
                    int g = (tig_color_get_green(sky_color) * ceil_lg) >> 8;
                    int b = (tig_color_get_blue(sky_color) * ceil_lb) >> 8;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                    color = tig_color_make(r, g, b);
                }
                out_row[width - 1 - col] = color;
            }
        }

        if (ceil_tex_valid) {
            raycast_texture_unlock();
        }
    }

    // Floor: perspective-projected plane, each pixel textured with the art
    // of the tile it lands on.
    // CE: Tight loop: per-row shade, per-tile art/light, inline nearest
    // sampling, flipped column write.
    {
        int last_tile_x = -1;
        int last_tile_y = -1;
        tig_art_id_t last_art_id = RAYCAST_TILE_NONE;
        tig_art_id_t floor_locked_art = TIG_ART_ID_INVALID;
        bool floor_tex_valid = false;
        bool floor_water = false;
        const uint32_t* floor_texels = NULL;
        int floor_tex_pitch = 0;
        int floor_tex_w = 0;
        int floor_tex_h = 0;
        int last_floor_tile_x = -1;
        int last_floor_tile_y = -1;
        int floor_lr = 255;
        int floor_lg = 255;
        int floor_lb = 255;

        for (y = horizon + 1; y < height; y++) {
            double row_dist = (height / 2.0) / (y - horizon);
            int shade_q = (int)(256.0 / (1.0 + row_dist * 0.15));
            uint32_t* out_row = pixels + y * pitch_px;
            for (col = 0; col < width; col++) {
                int tile_x = raycast_floor_i(cam_x + row_dist * ray_cos[col]);
                int tile_y = raycast_floor_i(cam_y + row_dist * ray_sin[col]);
                tig_art_id_t art_id;
                uint32_t color;
                double floor_x;
                double floor_y;

                if (tile_x != last_floor_tile_x || tile_y != last_floor_tile_y) {
                    double lr, lg, lb;
                    raycast_light_lookup((double)tile_x, (double)tile_y, &lr, &lg, &lb);
                    floor_lr = (int)lr;
                    floor_lg = (int)lg;
                    floor_lb = (int)lb;
                    last_floor_tile_x = tile_x;
                    last_floor_tile_y = tile_y;
                }

                if (tile_x < 0 || tile_x >= limit_x || tile_y < 0 || tile_y >= limit_y) {
                    art_id = RAYCAST_TILE_NONE;
                } else if (tile_x == last_tile_x && tile_y == last_tile_y) {
                    art_id = last_art_id;
                } else {
                    art_id = raycast_grid_floor_at(tile_x, tile_y);
                    last_tile_x = tile_x;
                    last_tile_y = tile_y;
                    last_art_id = art_id;
                }

                if (art_id != floor_locked_art) {
                    if (floor_tex_valid) {
                        raycast_texture_unlock();
                        floor_tex_valid = false;
                        floor_texels = NULL;
                    }
                    floor_locked_art = art_id;
                    floor_water = false;
                    if (art_id != RAYCAST_TILE_NONE) {
                        // CE: Blocked tile-type art (deep water) stays floor,
                        // but is rendered as a lowered surface below.
                        TigVideoBufferData td;
                        floor_water = tig_art_type(art_id) == TIG_ART_TYPE_TILE
                            && a_name_tile_is_blocking(art_id);
                        floor_tex_valid = raycast_texture_lock(art_id, &td);
                        if (floor_tex_valid) {
                            floor_texels = (const uint32_t*)td.pixels;
                            floor_tex_pitch = td.pitch / 4;
                            floor_tex_w = td.width;
                            floor_tex_h = td.height;
                        } else {
                            floor_locked_art = TIG_ART_ID_INVALID;
                        }
                    }
                }

                // CE: Water is a lowered floor surface: sample as if the
                // surface were further away so it sits below the ground.
                {
                    double eff_row_dist = floor_water ? row_dist * 1.3 : row_dist;
                    floor_x = cam_x + eff_row_dist * ray_cos[col];
                    floor_y = cam_y + eff_row_dist * ray_sin[col];
                }

                if (floor_tex_valid) {
                    int fx = raycast_floor_i(floor_x);
                    int fy = raycast_floor_i(floor_y);
                    int tx = (int)((floor_x - fx) * floor_tex_w);
                    int ty = (int)((floor_y - fy) * floor_tex_h);
                    uint32_t c;
                    int r, g, b;
                    if (tx < 0) tx = 0;
                    if (ty < 0) ty = 0;
                    if (tx >= floor_tex_w) tx = floor_tex_w - 1;
                    if (ty >= floor_tex_h) ty = floor_tex_h - 1;
                    c = floor_texels[ty * floor_tex_pitch + tx];
                    if (c == RAYCAST_TRANSPARENT_COLOR) {
                        c = tig_color_make(60, 44, 28);
                    }
                    r = (tig_color_get_red(c) * shade_q * floor_lr) >> 16;
                    g = (tig_color_get_green(c) * shade_q * floor_lg) >> 16;
                    b = (tig_color_get_blue(c) * shade_q * floor_lb) >> 16;
                    if (floor_water) {
                        // CE: Tint water blue-ish.
                        r = r * 3 / 5;
                        g = g * 4 / 5;
                    }
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                    color = tig_color_make(r, g, b);
                } else {
                    int v = (64 * shade_q) >> 8;
                    int r = (48 + v / 2) * floor_lr >> 8;
                    int g = (32 + v / 3) * floor_lg >> 8;
                    int b = (16 + v / 4) * floor_lb >> 8;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                    color = tig_color_make(r, g, b);
                }
                out_row[width - 1 - col] = color;
            }
        }

        if (floor_tex_valid) {
            raycast_texture_unlock();
        }
    }

    // Walls.
    // CE: Keep the texture locked across columns that hit the same art, so
    // we don't re-lock/unlock the video buffer for every screen column.
    tig_art_id_t locked_wall_art = TIG_ART_ID_INVALID;
    for (col = 0; col < width; col++) {
        zbuffer[col] = 1e9;
        double dir_x = ray_cos[col];
        double dir_y = ray_sin[col];
        int map_x = (int)floor(cam_x);
        int map_y = (int)floor(cam_y);
        double delta_x = fabs(1.0 / (dir_x == 0.0 ? 1e-9 : dir_x));
        double delta_y = fabs(1.0 / (dir_y == 0.0 ? 1e-9 : dir_y));
        int step_x;
        int step_y;
        double side_x;
        double side_y;
        double dist = 0.0;
        int side = 0;
        bool hit = false;
        tig_art_id_t hit_art_id = RAYCAST_TILE_NONE;
        double perp;
        int line_height;
        int draw_start;
        int draw_end;
        double wall_x;
        bool textured = false;
        TigVideoBufferData tex_data;
        double shade;
        double wall_light_r = 255.0;
        double wall_light_g = 255.0;
        double wall_light_b = 255.0;
        int i;

        if (dir_x < 0) {
            step_x = -1;
            side_x = (cam_x - map_x) * delta_x;
        } else {
            step_x = 1;
            side_x = (map_x + 1.0 - cam_x) * delta_x;
        }
        if (dir_y < 0) {
            step_y = -1;
            side_y = (cam_y - map_y) * delta_y;
        } else {
            step_y = 1;
            side_y = (map_y + 1.0 - cam_y) * delta_y;
        }

        for (i = 0; i < RAYCAST_MAX_STEPS; i++) {
            if (side_x < side_y) {
                dist = side_x;
                side_x += delta_x;
                map_x += step_x;
                side = 0;
            } else {
                dist = side_y;
                side_y += delta_y;
                map_y += step_y;
                side = 1;
            }
            if (dist > RAYCAST_MAX_DIST) {
                break;
            }
            if (map_x < 0 || map_x >= limit_x || map_y < 0 || map_y >= limit_y) {
                break;
            }
            hit_art_id = raycast_grid_wall_at(map_x, map_y);
            if (hit_art_id != RAYCAST_TILE_NONE) {
                hit = true;
                break;
            }
        }

        if (!hit) {
            continue;
        }

        perp = dist * (dir_x * cam_dir_x + dir_y * cam_dir_y);
        if (perp < 0.01) {
            perp = 0.01;
        }
        zbuffer[col] = perp;

        line_height = (int)(height / perp);
        draw_start = (height - line_height) / 2;
        if (draw_start < 0) {
            draw_start = 0;
        }
        draw_end = draw_start + line_height;
        if (draw_end > height) {
            draw_end = height;
        }

        wall_x = side == 0 ? cam_y + dist * dir_y : cam_x + dist * dir_x;
        wall_x -= floor(wall_x);

        // CE: Wall art is authored for the isometric view; pick the
        // rotation whose face is perpendicular to the ray so the texture
        // is not slanted, and use frame 0.
        int face_rot = -1;
        if (hit_art_id != RAYCAST_TILE_NO_TEXTURE && tig_art_type(hit_art_id) == TIG_ART_TYPE_WALL) {
            if (side == 0) {
                face_rot = dir_x > 0 ? 1 : 5;
            } else {
                face_rot = dir_y > 0 ? 7 : 3;
            }
            hit_art_id = tig_art_id_rotation_set(hit_art_id, face_rot);
            hit_art_id = tig_art_id_frame_set(hit_art_id, 0);
        }

        if (hit_art_id != RAYCAST_TILE_NO_TEXTURE && hit_art_id != locked_wall_art) {
            if (locked_wall_art != TIG_ART_ID_INVALID) {
                raycast_texture_unlock();
                locked_wall_art = TIG_ART_ID_INVALID;
            }
            textured = raycast_texture_lock(hit_art_id, &tex_data);
            if (textured) {
                locked_wall_art = hit_art_id;
                // CE: Remember a wall frame's height to scale NPC billboards.
                if (raycast_wall_tex_height == 0.0 && tig_art_type(hit_art_id) == TIG_ART_TYPE_WALL) {
                    raycast_wall_tex_height = tex_data.height;
                }
            }
        } else if (locked_wall_art != TIG_ART_ID_INVALID) {
            textured = true;
        } else {
            textured = false;
        }

        shade = 1.0 / (1.0 + perp * 0.15);

        // CE: Per-column lighting at the wall hit point, like the iso engine.
        {
            double wall_lr;
            double wall_lg;
            double wall_lb;
            raycast_light_lookup(cam_x + dist * dir_x, cam_y + dist * dir_y, &wall_lr, &wall_lg, &wall_lb);
            wall_light_r = wall_lr;
            wall_light_g = wall_lg;
            wall_light_b = wall_lb;
        }

        {
            // CE: Per-column vertical offset that undoes the iso shear of
            // the wall sprite, so wall faces render as rectangles. Opposite
            // faces (rotation r and r+4) are mirrored sprites, so the shear
            // sign follows the chosen face rotation, not the DDA side:
            // rotations 1 and 5 (west/east) shear positive, 3 and 7
            // (south/north) negative.
            double shear = (face_rot != -1 && (face_rot & 2) != 0) ? -RAYCAST_ISO_SHEAR : RAYCAST_ISO_SHEAR;
            // CE: Tight loop - incremental texel coords, inline nearest
            // sampling, fixed-point shade/light, flipped column write.
            {
                int shade_q = (int)(256.0 * shade);
                int wlr = (int)wall_light_r;
                int wlg = (int)wall_light_g;
                int wlb = (int)wall_light_b;
                int tex_w = textured ? tex_data.width : 0;
                int tex_h = textured ? tex_data.height : 0;
                int tex_pitch = textured ? tex_data.pitch / 4 : 0;
                const uint32_t* texels = textured ? (const uint32_t*)tex_data.pixels : NULL;
                int tx = (int)(wall_x * tex_w);
                double ty_step = (double)tex_h / (double)(draw_end - draw_start);
                double ty = shear * (wall_x - 0.5) * tex_h;
                int out_col = width - 1 - col;
                if (tx < 0) tx = 0;
                if (tx >= tex_w) tx = tex_w - 1;
                for (y = draw_start; y < draw_end; y++) {
                    int r, g, b;
                    if (textured) {
                        int tyi = (int)ty;
                        uint32_t c;
                        if (tyi < 0) tyi = 0;
                        if (tyi >= tex_h) tyi = tex_h - 1;
                        c = texels[tyi * tex_pitch + tx];
                        if (c == RAYCAST_TRANSPARENT_COLOR) {
                            // CE: Fill texel holes (e.g. the sheared transparent
                            // corners of wall art) with the solid wall color so
                            // wall edges render straight instead of ragged.
                            r = g = b = (160 * shade_q) >> 8;
                        } else {
                            r = (tig_color_get_red(c) * shade_q) >> 8;
                            g = (tig_color_get_green(c) * shade_q) >> 8;
                            b = (tig_color_get_blue(c) * shade_q) >> 8;
                        }
                    } else {
                        r = g = b = (160 * shade_q) >> 8;
                    }
                    r = (r * wlr) >> 8;
                    g = (g * wlg) >> 8;
                    b = (b * wlb) >> 8;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                    pixels[y * pitch_px + out_col] = tig_color_make(r, g, b);
                    ty += ty_step;
                }
            }
        }

    }

    if (locked_wall_art != TIG_ART_ID_INVALID) {
        raycast_texture_unlock();
    }

    // CE: NPCs render as billboards, far to near, with per-column depth
    // test against the wall zbuffer.
    if (raycast_critter_count > 0) {
        int order[RAYCAST_MAX_CRITTERS];
        double forwards[RAYCAST_MAX_CRITTERS];
        for (i = 0; i < raycast_critter_count; i++) {
            int64_t obj = raycast_critters[i];
            int64_t cloc = obj_field_int64_get(obj, OBJ_F_LOCATION);
            double dx = (double)location_get_x(cloc) + 0.5 - cam_x;
            double dy = (double)location_get_y(cloc) + 0.5 - cam_y;
            forwards[i] = dx * cam_dir_x + dy * cam_dir_y;
            order[i] = i;
        }
        for (i = 0; i < raycast_critter_count - 1; i++) {
            int j;
            for (j = i + 1; j < raycast_critter_count; j++) {
                if (forwards[order[j]] > forwards[order[i]]) {
                    int t = order[i];
                    order[i] = order[j];
                    order[j] = t;
                }
            }
        }
        for (i = 0; i < raycast_critter_count; i++) {
            int64_t obj = raycast_critters[order[i]];
            int64_t cloc = obj_field_int64_get(obj, OBJ_F_LOCATION);
            double dx = (double)location_get_x(cloc) + 0.5 - cam_x;
            double dy = (double)location_get_y(cloc) + 0.5 - cam_y;
            double forward = dx * cam_dir_x + dy * cam_dir_y;
            double right = dy * cam_dir_x - dx * cam_dir_y;
            double screen_x;
            double sprite_left;
            int size;
            int sprite_start;
            int sprite_end;
            int x0;
            int x1;
            int stripe;
            tig_art_id_t art_id;
            TigVideoBufferData tex_data;
            double critter_shade;
            double critter_lr = 255.0;
            double critter_lg = 255.0;
            double critter_lb = 255.0;

            if (forward < 0.05) {
                continue;
            }
            screen_x = width / 2.0 + focal * (right / forward);
            // CE: Scale the billboard by the NPC's real height relative to a
            // wall (a gnome is shorter than a human, the dog shorter still).
            {
                double height_scale = 1.0;
                if (raycast_wall_tex_height > 0.0) {
                    TigArtFrameData critter_frame;
                    tig_art_id_t check_art = obj_field_int32_get(obj, OBJ_F_CURRENT_AID);
                    if (tig_art_frame_data(check_art, &critter_frame) == TIG_OK && critter_frame.height > 0) {
                        height_scale = critter_frame.height / raycast_wall_tex_height;
                    }
                }
                size = (int)(height / forward * height_scale);
            }
            if (size <= 0) {
                continue;
            }
            sprite_start = (height - size) / 2;
            if (sprite_start < 0) {
                sprite_start = 0;
            }
            sprite_end = sprite_start + size;
            if (sprite_end > height) {
                sprite_end = height;
            }
            sprite_left = screen_x - size / 2.0;
            x0 = (int)sprite_left;
            x1 = (int)(sprite_left + size);
            if (x1 <= 0 || x0 >= width) {
                continue;
            }
            if (x0 < 0) {
                x0 = 0;
            }
            if (x1 > width) {
                x1 = width;
            }

            art_id = obj_field_int32_get(obj, OBJ_F_CURRENT_AID);
            if (art_id == TIG_ART_ID_INVALID) {
                art_id = obj_field_int32_get(obj, OBJ_F_AID);
            }
            art_id = tig_art_id_frame_set(art_id, 0);
            if (!raycast_texture_lock(art_id, &tex_data)) {
                continue;
            }
            critter_shade = 1.0 / (1.0 + forward * 0.15);
            // CE: Light the NPC like the iso engine does at its position.
            raycast_light_lookup((double)location_get_x(cloc), (double)location_get_y(cloc),
                &critter_lr, &critter_lg, &critter_lb);
            for (stripe = x0; stripe < x1; stripe++) {
                double u;
                if (zbuffer[stripe] <= forward) {
                    continue;
                }
                u = (stripe - sprite_left) / size;
                for (y = sprite_start; y < sprite_end; y++) {
                    double v = (double)(y - sprite_start) * tex_data.height / (double)(sprite_end - sprite_start);
                    bool transparent;
                    uint32_t color = raycast_sample_bilinear(&tex_data, u * tex_data.width, v, &transparent);
                    int red;
                    int green;
                    int blue;
                    if (transparent) {
                        continue;
                    }
                    red = (int)(tig_color_get_red(color) * critter_shade);
                    green = (int)(tig_color_get_green(color) * critter_shade);
                    blue = (int)(tig_color_get_blue(color) * critter_shade);
                    if (red > 255) {
                        red = 255;
                    }
                    if (green > 255) {
                        green = 255;
                    }
                    if (blue > 255) {
                        blue = 255;
                    }
                    pixels[y * pitch_px + (width - 1 - stripe)] = raycast_apply_light(tig_color_make(red, green, blue),
                        critter_lr, critter_lg, critter_lb);
                }
            }
            raycast_texture_unlock();
        }
    }

    tig_video_buffer_unlock(raycast_small_buffer);

    // CE: Upscale into the full-size frame buffer when rendering below full
    // res. Columns were already flipped at write time. At full res the small
    // buffer is presented directly.
    TigVideoBuffer* present_buffer = raycast_small_buffer;
    if (RAYCAST_RENDER_SCALE != 1) {
        tig_video_buffer_lock(raycast_frame_buffer);
        tig_video_buffer_data(raycast_frame_buffer, &fb_data);
        if (fb_data.bpp == 32) {
            uint32_t* dst_pixels = (uint32_t*)fb_data.pixels;
            int dst_pitch_px = fb_data.pitch / 4;
            tig_video_buffer_lock(raycast_small_buffer);
            tig_video_buffer_data(raycast_small_buffer, &fb_data);
            if (fb_data.bpp == 32) {
                const uint32_t* src_pixels = (const uint32_t*)fb_data.pixels;
                int src_pitch_px = fb_data.pitch / 4;
                for (y = 0; y < full_height; y++) {
                    const uint32_t* src_row = src_pixels + (y / RAYCAST_RENDER_SCALE) * src_pitch_px;
                    uint32_t* dst_row = dst_pixels + y * dst_pitch_px;
                    for (col = 0; col < full_width; col++) {
                        dst_row[col] = src_row[col / RAYCAST_RENDER_SCALE];
                    }
                }
            }
            tig_video_buffer_unlock(raycast_small_buffer);
        }
        tig_video_buffer_unlock(raycast_frame_buffer);
        present_buffer = raycast_frame_buffer;
    }

    free(ray_cos);
    free(ray_sin);
    free(zbuffer);

    src_rect.x = 0;
    src_rect.y = 0;
    src_rect.width = full_width;
    src_rect.height = full_height;
    dst_rect = *screen_rect;
    tig_window_copy_from_vbuffer(draw_info->window_handle, &dst_rect, present_buffer, &src_rect);
    last_present_buffer = present_buffer;
}
