#include "game/raycast.h"

#include <math.h>
#include <stdlib.h>

#include "game/location.h"
#include "game/obj.h"
#include "game/player.h"
#include "game/roof.h"
#include "game/sector.h"
#include "game/tile.h"
#include "game/tile_block.h"
#include "game/timeevent.h"

#define RAYCAST_PI 3.14159265358979323846
#define RAYCAST_FOV (66.0 * RAYCAST_PI / 180.0)
#define RAYCAST_MAX_DIST 64.0
#define RAYCAST_MAX_STEPS 128
#define RAYCAST_TRANSPARENT_COLOR tig_color_make(255, 0, 255)
// The scene is rendered at this multiple of the screen size and scaled down
// when blitted to the window, which smooths out the texel blocks.
#define RAYCAST_SUPERSAMPLE 2
#define RAYCAST_TEXTURE_CACHE_SIZE 16
// The isometric projection shears wall faces by 20/40 = 0.5 vertically per
// tile of horizontal run; wall textures are sampled with the inverse shear
// so they appear rectangular.
#define RAYCAST_ISO_SHEAR 0.5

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

// Checks whether the given tile blocks sight. If it does, an art id
// suitable for texturing is returned: the wall object's art when there is
// one, otherwise the tile's own art.
static bool raycast_tile_blocked(int64_t loc, tig_art_id_t* art_id_ptr)
{
    int64_t sec;
    Sector* sector;
    ObjectNode* node;

    *art_id_ptr = TIG_ART_ID_INVALID;

    sec = sector_id_from_loc(loc);
    if (sector_is_blocked(sec)) {
        return true;
    }

    if (sector_lock(sec, &sector)) {
        node = sector->objects.heads[tile_id_from_loc(loc)];
        while (node != NULL) {
            if (obj_field_int32_get(node->obj, OBJ_F_TYPE) == OBJ_TYPE_WALL) {
                tig_art_id_t art_id = obj_field_int32_get(node->obj, OBJ_F_CURRENT_AID);
                if (art_id == TIG_ART_ID_INVALID) {
                    art_id = obj_field_int32_get(node->obj, OBJ_F_AID);
                }
                *art_id_ptr = art_id;
                sector_unlock(sec);
                return true;
            }
            node = node->next;
        }
        sector_unlock(sec);
    }

    // CE: Walkability is defined by the sector block mask, not the tile art
    // flags (those are only used for targeting restrictions).
    if (tileblock_is_tile_blocked(loc)) {
        *art_id_ptr = tile_art_id_at(loc);
        return true;
    }

    return false;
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

    if (art_id == TIG_ART_ID_INVALID) {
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

    if (tig_art_type(art_id) == TIG_ART_TYPE_TILE) {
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
    TigVideoBufferData floor_tex_data;
    double* ray_cos;
    double* ray_sin;
    int col;
    int y;

    pc_obj = player_get_local_pc_obj();
    if (pc_obj == OBJ_HANDLE_NULL) {
        return;
    }

    screen_rect = draw_info->screen_rect;
    width = screen_rect->width * RAYCAST_SUPERSAMPLE;
    height = screen_rect->height * RAYCAST_SUPERSAMPLE;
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

    location_limits_get(&limit_x, &limit_y);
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

    // Sky (or indoor ceiling).
    for (y = 0; y < horizon; y++) {
        uint32_t color = raycast_sky_color(loc, y, horizon);
        for (col = 0; col < width; col++) {
            pixels[y * pitch_px + col] = color;
        }
    }

    // Floor: perspective-projected plane, each pixel textured with the art
    // of the tile it lands on.
    {
        int last_tile_x = -1;
        int last_tile_y = -1;
        tig_art_id_t last_art_id = TIG_ART_ID_INVALID;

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

                if (tile_x == last_tile_x && tile_y == last_tile_y) {
                    art_id = last_art_id;
                } else {
                    art_id = tile_art_id_at(location_make(tile_x, tile_y));
                    last_tile_x = tile_x;
                    last_tile_y = tile_y;
                    last_art_id = art_id;
                }

                if (art_id != TIG_ART_ID_INVALID && raycast_texture_lock(art_id, &floor_tex_data)) {
                    double tex_fx = (floor_x - floor(floor_x)) * floor_tex_data.width;
                    double tex_fy = (floor_y - floor(floor_y)) * floor_tex_data.height;
                    bool transparent;
                    int red;
                    int green;
                    int blue;
                    textured = true;
                    color = raycast_sample_bilinear(&floor_tex_data, tex_fx, tex_fy, &transparent);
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
        tig_art_id_t hit_art_id = TIG_ART_ID_INVALID;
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
            if (raycast_tile_blocked(location_make(map_x, map_y), &hit_art_id)) {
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
        // is not slanted.
        if (hit_art_id != TIG_ART_ID_INVALID && tig_art_type(hit_art_id) == TIG_ART_TYPE_WALL) {
            int face_rot;
            if (side == 0) {
                face_rot = dir_x > 0 ? 1 : 5;
            } else {
                face_rot = dir_y > 0 ? 7 : 3;
            }
            hit_art_id = tig_art_id_rotation_set(hit_art_id, face_rot);
        }

        if (hit_art_id != TIG_ART_ID_INVALID) {
            textured = raycast_texture_lock(hit_art_id, &tex_data);
        }

        shade = 1.0 / (1.0 + perp * 0.15);

        {
            // CE: Per-column vertical offset that undoes the iso shear of
            // the wall sprite, so wall faces render as rectangles. Walls
            // running along X shear with +0.5, walls along Y with -0.5.
            double along = side == 0 ? dir_y : dir_x;
            double shear = (side == 0 ? RAYCAST_ISO_SHEAR : -RAYCAST_ISO_SHEAR) * (along > 0 ? 1.0 : -1.0);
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
