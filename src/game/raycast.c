#include "game/raycast.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "game/location.h"
#include "game/obj.h"
#include "game/player.h"
#include "game/roof.h"
#include "game/sector.h"
#include "game/timeevent.h"

#define RAYCAST_PI 3.14159265358979323846
#define RAYCAST_FOV (66.0 * RAYCAST_PI / 180.0)
#define RAYCAST_MAX_DIST 64.0
#define RAYCAST_MAX_STEPS 128
#define RAYCAST_TRANSPARENT_COLOR tig_color_make(255, 0, 255)
#define RAYCAST_TEXTURE_CACHE_SIZE 16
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

typedef struct RaycastTextureCacheEntry {
    tig_art_id_t art_id;
    TigVideoBuffer* video_buffer;
} RaycastTextureCacheEntry;

static TigVideoBuffer* raycast_frame_buffer;
static int raycast_frame_buffer_width = -1;
static int raycast_frame_buffer_height = -1;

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
                    if (obj_type == OBJ_TYPE_WALL) {
                        raycast_wall_grid[idx] = art_id;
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
                    if (obj_art_id != RAYCAST_TILE_NONE) {
                        raycast_wall_grid[idx] = obj_art_id;
                    } else if (sector->tiles.art_ids[t] != TIG_ART_ID_INVALID) {
                        raycast_wall_grid[idx] = sector->tiles.art_ids[t];
                    } else {
                        raycast_wall_grid[idx] = RAYCAST_TILE_NO_TEXTURE;
                    }
                }
            }
            sector_unlock(sec);
        }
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
    int64_t pc_obj;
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
    int col;
    int y;

    pc_obj = player_get_local_pc_obj();
    if (pc_obj == OBJ_HANDLE_NULL) {
        return;
    }

    screen_rect = draw_info->screen_rect;
    width = screen_rect->width;
    height = screen_rect->height;
    if (width <= 0 || height <= 0) {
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
    raycast_build_grids(loc);

    if (raycast_frame_buffer == NULL
        || width != raycast_frame_buffer_width
        || height != raycast_frame_buffer_height) {
        if (raycast_frame_buffer != NULL) {
            tig_video_buffer_destroy(raycast_frame_buffer);
            raycast_frame_buffer = NULL;
        }
        create_info.flags = 0;
        create_info.width = width;
        create_info.height = height;
        create_info.background_color = 0;
        create_info.color_key = 0;
        if (tig_video_buffer_create(&create_info, &raycast_frame_buffer) != TIG_OK) {
            raycast_frame_buffer = NULL;
            return;
        }
        raycast_frame_buffer_width = width;
        raycast_frame_buffer_height = height;
    }

    tig_video_buffer_lock(raycast_frame_buffer);
    tig_video_buffer_data(raycast_frame_buffer, &fb_data);
    if (fb_data.bpp != 32) {
        tig_video_buffer_unlock(raycast_frame_buffer);
        return;
    }
    pixels = (uint32_t*)fb_data.pixels;
    pitch_px = fb_data.pitch / 4;

    horizon = height / 2;
    focal = (width / 2.0) / tan(RAYCAST_FOV / 2.0);

    ray_cos = (double*)malloc(sizeof(double) * width);
    ray_sin = (double*)malloc(sizeof(double) * width);
    if (ray_cos == NULL || ray_sin == NULL) {
        free(ray_cos);
        free(ray_sin);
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

    // Ceiling: perspective-cast roof plane at wall-top height where the
    // tile is covered by a roof, sky (time-of-day tint) elsewhere.
    for (y = 0; y < horizon; y++) {
        double row_dist = (height / 2.0) / (horizon - y);
        double shade = 1.0 / (1.0 + row_dist * 0.15);
        for (col = 0; col < width; col++) {
            double ceil_x = cam_x + row_dist * ray_cos[col];
            double ceil_y = cam_y + row_dist * ray_sin[col];
            int tile_x = (int)floor(ceil_x);
            int tile_y = (int)floor(ceil_y);
            tig_art_id_t roof_art_id = RAYCAST_TILE_NONE;
            uint32_t color;

            if (tile_x >= 0 && tile_x < limit_x && tile_y >= 0 && tile_y < limit_y) {
                roof_art_id = raycast_grid_roof_at(tile_x, tile_y);
            }

            if (roof_art_id != RAYCAST_TILE_NONE && !tig_art_roof_id_fill_get(roof_art_id)) {
                TigVideoBufferData tex_data;
                if (raycast_texture_lock(roof_art_id, &tex_data)) {
                    // The roof piece covers a 4x4 tile block.
                    double u = ((tile_x & 3) + (ceil_x - floor(ceil_x))) / 4.0;
                    double v = ((tile_y & 3) + (ceil_y - floor(ceil_y))) / 4.0;
                    bool transparent;
                    int red;
                    int green;
                    int blue;
                    color = raycast_sample_bilinear(&tex_data, u * tex_data.width, v * tex_data.height, &transparent);
                    raycast_texture_unlock();
                    if (transparent) {
                        color = raycast_sky_color(loc, y, horizon);
                    } else {
                        red = (int)(tig_color_get_red(color) * shade);
                        green = (int)(tig_color_get_green(color) * shade);
                        blue = (int)(tig_color_get_blue(color) * shade);
                        if (red > 255) {
                            red = 255;
                        }
                        if (green > 255) {
                            green = 255;
                        }
                        if (blue > 255) {
                            blue = 255;
                        }
                        color = tig_color_make(red, green, blue);
                    }
                } else {
                    color = raycast_sky_color(loc, y, horizon);
                }
            } else {
                color = raycast_sky_color(loc, y, horizon);
            }
            pixels[y * pitch_px + col] = color;
        }
    }

    // Floor: perspective-projected plane, each pixel textured with the art
    // of the tile it lands on.
    {
        int last_tile_x = -1;
        int last_tile_y = -1;
        tig_art_id_t last_art_id = RAYCAST_TILE_NONE;

        for (y = horizon + 1; y < height; y++) {
            double row_dist = (height / 2.0) / (y - horizon);
            double shade = 1.0 / (1.0 + row_dist * 0.15);
            for (col = 0; col < width; col++) {
                double floor_x = cam_x + row_dist * ray_cos[col];
                double floor_y = cam_y + row_dist * ray_sin[col];
                int tile_x = (int)floor(floor_x);
                int tile_y = (int)floor(floor_y);
                tig_art_id_t art_id;
                uint32_t color;
                bool textured = false;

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

                if (art_id != RAYCAST_TILE_NONE) {
                    TigVideoBufferData tex_data;
                    if (raycast_texture_lock(art_id, &tex_data)) {
                        double tex_fx = (floor_x - floor(floor_x)) * tex_data.width;
                        double tex_fy = (floor_y - floor(floor_y)) * tex_data.height;
                        bool transparent;
                        int red;
                        int green;
                        int blue;
                        textured = true;
                        color = raycast_sample_bilinear(&tex_data, tex_fx, tex_fy, &transparent);
                        raycast_texture_unlock();
                        if (transparent) {
                            color = tig_color_make(60, 44, 28);
                        }
                        red = (int)(tig_color_get_red(color) * shade);
                        green = (int)(tig_color_get_green(color) * shade);
                        blue = (int)(tig_color_get_blue(color) * shade);
                        if (red > 255) {
                            red = 255;
                        }
                        if (green > 255) {
                            green = 255;
                        }
                        if (blue > 255) {
                            blue = 255;
                        }
                        color = tig_color_make(red, green, blue);
                    }
                }

                if (!textured) {
                    int v = (int)(64.0 * shade);
                    color = tig_color_make(48 + v / 2, 32 + v / 3, 16 + v / 4);
                }
                pixels[y * pitch_px + col] = color;
            }
        }
    }

    // Walls.
    for (col = 0; col < width; col++) {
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

        if (hit_art_id != RAYCAST_TILE_NO_TEXTURE) {
            textured = raycast_texture_lock(hit_art_id, &tex_data);
        }

        shade = 1.0 / (1.0 + perp * 0.15);

        {
            // CE: Per-column vertical offset that undoes the iso shear of
            // the wall sprite, so wall faces render as rectangles. Opposite
            // faces (rotation r and r+4) are mirrored sprites, so the shear
            // sign follows the chosen face rotation, not the DDA side:
            // rotations 1 and 5 (west/east) shear positive, 3 and 7
            // (south/north) negative.
            double shear = (face_rot != -1 && (face_rot & 2) != 0) ? -RAYCAST_ISO_SHEAR : RAYCAST_ISO_SHEAR;
            for (y = draw_start; y < draw_end; y++) {
                uint32_t color;
                if (textured) {
                    double tex_fx = wall_x * tex_data.width;
                    double tex_fy = (y - draw_start) * (double)tex_data.height / (draw_end - draw_start)
                        + shear * (wall_x - 0.5) * tex_data.height;
                    bool transparent;
                    int red;
                    int green;
                    int blue;
                    color = raycast_sample_bilinear(&tex_data, tex_fx, tex_fy, &transparent);
                    if (transparent) {
                        continue;
                    }
                    red = (int)(tig_color_get_red(color) * shade);
                    green = (int)(tig_color_get_green(color) * shade);
                    blue = (int)(tig_color_get_blue(color) * shade);
                    if (red > 255) {
                        red = 255;
                    }
                    if (green > 255) {
                        green = 255;
                    }
                    if (blue > 255) {
                        blue = 255;
                    }
                    color = tig_color_make(red, green, blue);
                } else {
                    int v = (int)(160.0 * shade);
                    if (v > 255) {
                        v = 255;
                    }
                    color = tig_color_make(v, v, v);
                }
                pixels[y * pitch_px + col] = color;
            }
        }

        if (textured) {
            raycast_texture_unlock();
        }
    }

    free(ray_cos);
    free(ray_sin);
    tig_video_buffer_unlock(raycast_frame_buffer);

    src_rect.x = 0;
    src_rect.y = 0;
    src_rect.width = width;
    src_rect.height = height;
    dst_rect = *screen_rect;
    tig_window_copy_from_vbuffer(draw_info->window_handle, &dst_rect, raycast_frame_buffer, &src_rect);
}
