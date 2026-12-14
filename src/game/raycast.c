#include "game/raycast.h"

#include <math.h>
#include <stdlib.h>

#include "game/location.h"
#include "game/obj.h"
#include "game/player.h"
#include "game/sector.h"
#include "game/tile.h"
#include "game/tile_block.h"

#define RAYCAST_PI 3.14159265358979323846
#define RAYCAST_FOV (66.0 * RAYCAST_PI / 180.0)
#define RAYCAST_MAX_DIST 64.0
#define RAYCAST_MAX_STEPS 128
#define RAYCAST_TRANSPARENT_COLOR tig_color_make(255, 0, 255)
// The scene is rendered at this multiple of the screen size and scaled down
// when blitted to the window, which smooths out the texel blocks.
#define RAYCAST_SUPERSAMPLE 2

static TigVideoBuffer* raycast_frame_buffer;
static int raycast_frame_buffer_width = -1;
static int raycast_frame_buffer_height = -1;

static TigVideoBuffer* raycast_texture_buffer;
static tig_art_id_t raycast_texture_art_id = TIG_ART_ID_INVALID;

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

// Renders the given wall art frame into the texture scratch buffer and locks
// it. Returns false if the art is not available.
static bool raycast_texture_lock(tig_art_id_t art_id, TigVideoBufferData* data)
{
    TigArtFrameData frame_data;
    TigVideoBufferCreateInfo create_info;
    TigArtBlitInfo blit_info;
    TigRect rect;

    if (art_id == raycast_texture_art_id && raycast_texture_buffer != NULL) {
        tig_video_buffer_lock(raycast_texture_buffer);
        tig_video_buffer_data(raycast_texture_buffer, data);
        return true;
    }

    if (tig_art_frame_data(art_id, &frame_data) != TIG_OK) {
        return false;
    }

    if (raycast_texture_buffer != NULL) {
        tig_video_buffer_destroy(raycast_texture_buffer);
        raycast_texture_buffer = NULL;
    }
    create_info.flags = 0;
    create_info.width = frame_data.width;
    create_info.height = frame_data.height;
    create_info.background_color = RAYCAST_TRANSPARENT_COLOR;
    create_info.color_key = RAYCAST_TRANSPARENT_COLOR;
    if (tig_video_buffer_create(&create_info, &raycast_texture_buffer) != TIG_OK) {
        raycast_texture_buffer = NULL;
        return false;
    }

    rect.x = 0;
    rect.y = 0;
    rect.width = frame_data.width;
    rect.height = frame_data.height;

    blit_info.flags = TIG_ART_BLT_PALETTE_ORIGINAL;
    blit_info.art_id = art_id;
    blit_info.src_rect = &rect;
    blit_info.dst_video_buffer = raycast_texture_buffer;
    blit_info.dst_rect = &rect;
    tig_art_blit(&blit_info);

    tig_video_buffer_lock(raycast_texture_buffer);
    tig_video_buffer_data(raycast_texture_buffer, data);
    raycast_texture_art_id = art_id;
    return true;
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
    location_xy(loc, &loc_x, &loc_y);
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

    // Ceiling and floor with a simple vertical gradient.
    horizon = height / 2;
    for (y = 0; y < height; y++) {
        uint32_t color;
        if (y < horizon) {
            int v = (int)(48.0 * (1.0 - (double)y / horizon));
            color = tig_color_make(16 + v / 3, 16 + v / 3, 32 + v / 2);
        } else {
            int v = (int)(64.0 * (1.0 - (double)(y - horizon) / (height - horizon)));
            color = tig_color_make(48 + v / 2, 32 + v / 3, 16 + v / 4);
        }
        for (col = 0; col < width; col++) {
            pixels[y * pitch_px + col] = color;
        }
    }

    location_limits_get(&limit_x, &limit_y);
    focal = (width / 2.0) / tan(RAYCAST_FOV / 2.0);

    for (col = 0; col < width; col++) {
        double ray_angle = cam_angle + atan((col - width / 2.0) / focal);
        double dir_x = cos(ray_angle);
        double dir_y = sin(ray_angle);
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

        perp = dist * cos(ray_angle - cam_angle);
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

        if (hit_art_id != TIG_ART_ID_INVALID) {
            textured = raycast_texture_lock(hit_art_id, &tex_data);
        }

        shade = 1.0 / (1.0 + perp * 0.15);

        for (y = draw_start; y < draw_end; y++) {
            uint32_t color;
            if (textured) {
                int tex_x = (int)(wall_x * tex_data.width);
                int tex_y = (y - draw_start) * tex_data.height / (draw_end - draw_start);
                int red;
                int green;
                int blue;
                if (tex_x >= tex_data.width) {
                    tex_x = tex_data.width - 1;
                }
                if (tex_y >= tex_data.height) {
                    tex_y = tex_data.height - 1;
                }
                color = ((uint32_t*)tex_data.pixels)[tex_y * (tex_data.pitch / 4) + tex_x];
                if (color == RAYCAST_TRANSPARENT_COLOR) {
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

        if (textured) {
            tig_video_buffer_unlock(raycast_texture_buffer);
        }
    }

    tig_video_buffer_unlock(raycast_frame_buffer);

    src_rect.x = 0;
    src_rect.y = 0;
    src_rect.width = width;
    src_rect.height = height;
    dst_rect = *screen_rect;
    tig_window_copy_from_vbuffer(draw_info->window_handle, &dst_rect, raycast_frame_buffer, &src_rect);
}
