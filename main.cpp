#ifdef ARDUINO
#include <Arduino.h>
#include "lvglDrivers.h"

/* ========================================================================== */
/* MACROS ET CONSTANTES                          */
/* ========================================================================== */

// Définition des broches pour le pilotage de la matrice LED (Protocole HUB75)
#define PIN_R1 D0
#define PIN_G1 D1
#define PIN_B1 D2 
#define PIN_R2 D3
#define PIN_G2 D4
#define PIN_B2 D5
#define PIN_A  A0
#define PIN_B  A1
#define PIN_C  A2
#define PIN_D  A3
#define PIN_CLK D8
#define PIN_LAT D9
#define PIN_OE  D10

// Paramètres de la matrice et de l'affichage
#define MATRIX_WIDTH 64
#define MATRIX_HEIGHT 32
#define SCALE_FACTOR 5 

#define DRAW_AREA_WIDTH (MATRIX_WIDTH * SCALE_FACTOR)   
#define DRAW_AREA_HEIGHT (MATRIX_HEIGHT * SCALE_FACTOR) 

/* ========================================================================== */
/* VARIABLES GLOBALES                               */
/* ========================================================================== */

// Buffers vidéo internes (séparés par couleur pour optimiser le rafraîchissement)
uint8_t framebuffer_R[MATRIX_WIDTH][MATRIX_HEIGHT];
uint8_t framebuffer_G[MATRIX_WIDTH][MATRIX_HEIGHT];
uint8_t framebuffer_B[MATRIX_WIDTH][MATRIX_HEIGHT];

// Buffers pour la fonctionnalité "Annuler" (Undo)
uint8_t undo_R[MATRIX_WIDTH][MATRIX_HEIGHT];
uint8_t undo_G[MATRIX_WIDTH][MATRIX_HEIGHT];
uint8_t undo_B[MATRIX_WIDTH][MATRIX_HEIGHT];
bool can_undo = false;

// Objets LVGL principaux
lv_obj_t * canvas;
// Buffer mémoire pour le canvas LVGL (aligné sur 4 octets pour les performances)
static lv_color_t canvas_buf[MATRIX_WIDTH * MATRIX_HEIGHT] __attribute__((aligned(4)));

// État actuel de l'outil de dessin
uint8_t brush_r = 1, brush_g = 1, brush_b = 1; 
int current_brush_size = 1; 
int current_shape_size = 1; 
int current_draw_mode = 0; // 0: Dessin libre, 1: Formes
static int last_matrix_x = -1, last_matrix_y = -1;

// Éléments FreeRTOS
TaskHandle_t MatrixTaskHandle;
SemaphoreHandle_t fb_mutex; // Mutex pour protéger l'accès concurrent aux framebuffers

// Éléments d'interface utilisateur (UI)
lv_obj_t * screen_menu;
lv_obj_t * screen_app;
lv_obj_t * tool_btns[3];
lv_obj_t * shape_size_btns[3];
lv_obj_t * shape_btns[4];
lv_obj_t * color_btns[8];
lv_obj_t * btn_s1, * btn_s2, * btn_s3, * btn_fill;
lv_obj_t * btn_rect, * btn_circle, * btn_triangle, * btn_cross;
lv_obj_t * btn_shape_s1, * btn_shape_s2, * btn_shape_s3;

/* ========================================================================== */
/* FONCTIONS                                    */
/* ========================================================================== */

/**
 * @brief Convertit des composantes RGB binaires en couleur LVGL (RGB565/RGB888).
 * * @param r Composante rouge (0 ou 1)
 * @param g Composante verte (0 ou 1)
 * @param b Composante bleue (0 ou 1)
 * @return lv_color_t Couleur formatée pour LVGL
 */
lv_color_t get_lvgl_color(uint8_t r, uint8_t g, uint8_t b) {
    if(r==0 && g==0 && b==0) return lv_color_hex(0x222222); // Noir "doux" pour le fond
    if(r==1 && g==0 && b==0) return lv_color_hex(0xFF0000); 
    if(r==0 && g==1 && b==0) return lv_color_hex(0x00FF00); 
    if(r==0 && g==0 && b==1) return lv_color_hex(0x0000FF); 
    if(r==1 && g==1 && b==0) return lv_color_hex(0xFFFF00); 
    if(r==0 && g==1 && b==1) return lv_color_hex(0x00FFFF); 
    if(r==1 && g==0 && b==1) return lv_color_hex(0xFF00FF); 
    return lv_color_hex(0xFFFFFF); 
}

/**
 * @brief Sauvegarde l'état actuel des framebuffers pour permettre l'annulation.
 * Utilise un mutex pour éviter toute corruption des données pendant la copie.
 */
void save_undo_state() {
    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        for(int x=0; x<MATRIX_WIDTH; x++) {
            for(int y=0; y<MATRIX_HEIGHT; y++) {
                undo_R[x][y] = framebuffer_R[x][y];
                undo_G[x][y] = framebuffer_G[x][y];
                undo_B[x][y] = framebuffer_B[x][y];
            }
        }
        can_undo = true;
        xSemaphoreGive(fb_mutex);
    }
}

/**
 * @brief Applique un pixel à la fois dans le buffer de la matrice et dans le canvas LVGL.
 * Doit être appelée à l'intérieur d'un bloc protégé par le mutex.
 */
void set_pixel_internal(int x, int y, uint8_t r, uint8_t g, uint8_t b, lv_color_t color) {
    if(x < 0 || x >= MATRIX_WIDTH || y < 0 || y >= MATRIX_HEIGHT) return;
    framebuffer_R[x][y] = r;
    framebuffer_G[x][y] = g;
    framebuffer_B[x][y] = b;
    lv_canvas_set_px(canvas, x, y, color, LV_OPA_COVER);
}

/**
 * @brief Dessine un point en fonction de la taille actuelle du pinceau.
 */
void draw_single_pixel(int center_x, int center_y) {
    int offset = current_brush_size / 2;
    int end_offset = current_brush_size - offset - 1; 
    lv_color_t color = get_lvgl_color(brush_r, brush_g, brush_b);
    
    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        for(int dx = -offset; dx <= end_offset; dx++) {
            for(int dy = -offset; dy <= end_offset; dy++) {
                set_pixel_internal(center_x + dx, center_y + dy, brush_r, brush_g, brush_b, color);
            }
        }
        xSemaphoreGive(fb_mutex);
    }
}

/**
 * @brief Dessine une forme géométrique centrée sur (cx, cy).
 * * @param shape_type Type de forme (1: Carré, 2: Cercle, 3: Triangle, 4: Croix)
 * @param cx Coordonnée X du centre
 * @param cy Coordonnée Y du centre
 */
void draw_shape(int shape_type, int cx, int cy) {
    lv_color_t color = get_lvgl_color(brush_r, brush_g, brush_b);
    int s = current_shape_size * 3; 

    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if(shape_type == 1) { // Carré plein
            for(int dx = -s; dx <= s; dx++) {
                for(int dy = -s; dy <= s; dy++) set_pixel_internal(cx + dx, cy + dy, brush_r, brush_g, brush_b, color);
            }
        }
        else if(shape_type == 2) { // Cercle (équation x^2 + y^2 <= r^2)
            for(int dx = -s; dx <= s; dx++) {
                for(int dy = -s; dy <= s; dy++) {
                    if(dx*dx + dy*dy <= s*s) set_pixel_internal(cx + dx, cy + dy, brush_r, brush_g, brush_b, color);
                }
            }
        }
        else if(shape_type == 3) { // Triangle (pointant vers le haut)
            for(int dy = -s; dy <= s; dy++) {
                int w = dy + s; 
                for(int dx = -w; dx <= w; dx++) set_pixel_internal(cx + dx, cy + dy, brush_r, brush_g, brush_b, color);
            }
        }
        else if(shape_type == 4) { // Croix
            int t = current_shape_size; 
            for(int dx = -s; dx <= s; dx++) {
                for(int dy = -t; dy <= t; dy++) set_pixel_internal(cx + dx, cy + dy, brush_r, brush_g, brush_b, color);
            }
            for(int dy = -s; dy <= s; dy++) {
                for(int dx = -t; dx <= t; dx++) set_pixel_internal(cx + dx, cy + dy, brush_r, brush_g, brush_b, color);
            }
        }
        xSemaphoreGive(fb_mutex);
    }
}

/**
 * @brief Callback déclenché lors d'une interaction tactile sur la zone de dessin.
 * Gère le clic initial et le glissement continu (Interpolation via Bresenham).
 */
static void draw_area_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        lv_indev_t * indev = lv_indev_get_act();
        if(indev == NULL) return;
        
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        
        // Conversion des coordonnées de l'écran (tactile) vers les coordonnées de la matrice
        int rel_x = p.x - 110; 
        int rel_y = p.y - 10;
        int matrix_x = rel_x / SCALE_FACTOR;
        int matrix_y = rel_y / SCALE_FACTOR;
        
        if (code == LV_EVENT_PRESSED) {
            save_undo_state(); // Point de sauvegarde avant le nouveau trait
            if(current_draw_mode == 0) {
                draw_single_pixel(matrix_x, matrix_y);
            } else {
                draw_shape(current_draw_mode, matrix_x, matrix_y);
            }
            lv_obj_invalidate(canvas); // Force le rafraîchissement UI
            last_matrix_x = matrix_x;
            last_matrix_y = matrix_y;
        } 
        else if (code == LV_EVENT_PRESSING) {
            if(current_draw_mode == 0) { 
                // Algorithme de Bresenham pour tracer une ligne continue entre les points interpolés
                if (last_matrix_x != -1 && last_matrix_y != -1) {
                    int x0 = last_matrix_x, y0 = last_matrix_y;
                    int x1 = matrix_x, y1 = matrix_y;
                    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
                    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
                    int err = dx + dy, e2;
                    
                    for (;;) {
                        draw_single_pixel(x0, y0);
                        if (x0 == x1 && y0 == y1) break;
                        e2 = 2 * err;
                        if (e2 >= dy) { err += dy; x0 += sx; }
                        if (e2 <= dx) { err += dx; y0 += sy; }
                    }
                    lv_obj_invalidate(canvas); 
                }
                last_matrix_x = matrix_x;
                last_matrix_y = matrix_y;
            }
        }
    } 
    else if (code == LV_EVENT_RELEASED) {
        // Réinitialise le traçage à la fin du mouvement tactile
        last_matrix_x = -1; last_matrix_y = -1;
    }
}

/* --- Callbacks des boutons de l'interface --- */

static void btn_color_cb(lv_event_t * e) {
    int color_code = (int)(intptr_t)lv_event_get_user_data(e);
    // Extraction des composantes RGB depuis le code couleur (masquage bit à bit)
    brush_r = (color_code & 0x01) ? 1 : 0; 
    brush_g = (color_code & 0x02) ? 1 : 0; 
    brush_b = (color_code & 0x04) ? 1 : 0; 

    // Mise à jour visuelle du bouton sélectionné
    lv_obj_t * clicked = (lv_obj_t *)lv_event_get_target(e);
    for(int i=0; i<8; i++) {
        lv_obj_remove_state(color_btns[i], LV_STATE_CHECKED);
    }
    lv_obj_add_state(clicked, LV_STATE_CHECKED);
}

static void btn_size_cb(lv_event_t * e) {
    current_brush_size = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t * clicked = (lv_obj_t *)lv_event_get_target(e);
    for(int i=0; i<3; i++) {
        lv_obj_remove_state(tool_btns[i], LV_STATE_CHECKED);
    }
    lv_obj_add_state(clicked, LV_STATE_CHECKED);
}

static void btn_shape_size_cb(lv_event_t * e) {
    current_shape_size = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t * clicked = (lv_obj_t *)lv_event_get_target(e);
    for(int i=0; i<3; i++) {
        lv_obj_remove_state(shape_size_btns[i], LV_STATE_CHECKED);
    }
    lv_obj_add_state(clicked, LV_STATE_CHECKED);
}

static void btn_shape_cb(lv_event_t * e) {
    current_draw_mode = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t * clicked = (lv_obj_t *)lv_event_get_target(e);
    for(int i=0; i<4; i++) {
        lv_obj_remove_state(shape_btns[i], LV_STATE_CHECKED);
    }
    lv_obj_add_state(clicked, LV_STATE_CHECKED);
}

static void btn_fill_cb(lv_event_t * e) {
    save_undo_state(); 
    lv_color_t color = get_lvgl_color(brush_r, brush_g, brush_b);
    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        for(int x=0; x<MATRIX_WIDTH; x++) {
            for(int y=0; y<MATRIX_HEIGHT; y++) {
                framebuffer_R[x][y] = brush_r;
                framebuffer_G[x][y] = brush_g;
                framebuffer_B[x][y] = brush_b;
                lv_canvas_set_px(canvas, x, y, color, LV_OPA_COVER);
            }
        }
        xSemaphoreGive(fb_mutex);
    }
    lv_obj_invalidate(canvas);
}

static void btn_clear_cb(lv_event_t * e) {
    save_undo_state(); 
    lv_color_t black = lv_color_hex(0x222222);
    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        for(int x=0; x<MATRIX_WIDTH; x++) {
            for(int y=0; y<MATRIX_HEIGHT; y++) {
                framebuffer_R[x][y] = 0;
                framebuffer_G[x][y] = 0;
                framebuffer_B[x][y] = 0;
                lv_canvas_set_px(canvas, x, y, black, LV_OPA_COVER);
            }
        }
        xSemaphoreGive(fb_mutex);
    }
    lv_obj_invalidate(canvas);
}

static void btn_undo_cb(lv_event_t * e) {
    if(!can_undo) return;
    if(xSemaphoreTake(fb_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        for(int x=0; x<MATRIX_WIDTH; x++) {
            for(int y=0; y<MATRIX_HEIGHT; y++) {
                // Restauration depuis les buffers undo
                framebuffer_R[x][y] = undo_R[x][y];
                framebuffer_G[x][y] = undo_G[x][y];
                framebuffer_B[x][y] = undo_B[x][y];
                lv_color_t color = get_lvgl_color(undo_R[x][y], undo_G[x][y], undo_B[x][y]);
                lv_canvas_set_px(canvas, x, y, color, LV_OPA_COVER);
            }
        }
        xSemaphoreGive(fb_mutex);
    }
    lv_obj_invalidate(canvas);
}

/**
 * @brief Gestion du changement de vue : Menu principal -> Application
 */
static void start_app_cb(lv_event_t * e) {
    int mode = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_add_flag(screen_menu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(screen_app, LV_OBJ_FLAG_HIDDEN);

    // Affiche/Masque les menus en fonction du mode choisi (Libre ou Formes)
    if (mode == 0) {
        current_draw_mode = 0;
        lv_obj_remove_flag(btn_s1, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_s2, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_s3, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_fill, LV_OBJ_FLAG_HIDDEN);
        
        lv_obj_add_flag(btn_shape_s1, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_shape_s2, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_shape_s3, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_rect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_circle, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_triangle, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_cross, LV_OBJ_FLAG_HIDDEN);
    } else {
        current_draw_mode = 1;
        lv_obj_add_flag(btn_s1, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_s2, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_s3, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(btn_fill, LV_OBJ_FLAG_HIDDEN);
        
        lv_obj_remove_flag(btn_shape_s1, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_shape_s2, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_shape_s3, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_rect, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_circle, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_triangle, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(btn_cross, LV_OBJ_FLAG_HIDDEN);
    }
}

static void back_to_menu_cb(lv_event_t * e) {
    lv_obj_add_flag(screen_app, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(screen_menu, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief Helper pour créer un bouton de couleur dans la palette de l'application
 */
void create_color_btn(int index, int x, int y, uint32_t hex_color, int color_code) {
    lv_obj_t * btn = lv_button_create(screen_app);
    lv_obj_set_size(btn, 35, 35); 
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_bg_color(btn, lv_color_hex(hex_color), 0);
    
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 3, LV_STATE_CHECKED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xFFFFFF), LV_STATE_CHECKED);

    lv_obj_add_event_cb(btn, btn_color_cb, LV_EVENT_CLICKED, (void*)(intptr_t)color_code);
    color_btns[index] = btn;
}

/**
 * @brief Initialisation complète de l'interface graphique (GUI) via LVGL.
 * Construit l'écran du menu et l'écran principal de l'application.
 */
void testLvgl()
{
    // --- Écran Menu ---
    screen_menu = lv_obj_create(lv_screen_active());
    lv_obj_set_size(screen_menu, 480, 272);
    lv_obj_set_style_pad_all(screen_menu, 0, 0);
    lv_obj_set_style_border_width(screen_menu, 0, 0);

    lv_obj_t * title = lv_label_create(screen_menu);
    lv_label_set_text(title, "MATRIX STUDIO");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 40);

    // Bouton Mode Dessin
    lv_obj_t * btn_mode_dessin = lv_button_create(screen_menu);
    lv_obj_set_size(btn_mode_dessin, 200, 60);
    lv_obj_align(btn_mode_dessin, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_style_bg_color(btn_mode_dessin, lv_color_hex(0x0066CC), 0);
    lv_obj_add_event_cb(btn_mode_dessin, start_app_cb, LV_EVENT_CLICKED, (void*)(intptr_t)0);
    lv_obj_t * lbl_d = lv_label_create(btn_mode_dessin);
    lv_label_set_text(lbl_d, "Dessin Libre");
    lv_obj_center(lbl_d);

    // Bouton Mode Formes
    lv_obj_t * btn_mode_formes = lv_button_create(screen_menu);
    lv_obj_set_size(btn_mode_formes, 200, 60);
    lv_obj_align(btn_mode_formes, LV_ALIGN_CENTER, 0, 60);
    lv_obj_set_style_bg_color(btn_mode_formes, lv_color_hex(0xAA5500), 0);
    lv_obj_add_event_cb(btn_mode_formes, start_app_cb, LV_EVENT_CLICKED, (void*)(intptr_t)1);
    lv_obj_t * lbl_f = lv_label_create(btn_mode_formes);
    lv_label_set_text(lbl_f, "Formes (Tampon)");
    lv_obj_center(lbl_f);

    // --- Écran Application Principale ---
    screen_app = lv_obj_create(lv_screen_active());
    lv_obj_set_size(screen_app, 480, 272);
    lv_obj_set_style_pad_all(screen_app, 0, 0);
    lv_obj_set_style_border_width(screen_app, 0, 0);
    lv_obj_add_flag(screen_app, LV_OBJ_FLAG_HIDDEN);

    // Zone tactile pour attraper les événements de dessin
    lv_obj_t * touch_area = lv_obj_create(screen_app);
    lv_obj_set_size(touch_area, DRAW_AREA_WIDTH, DRAW_AREA_HEIGHT);
    lv_obj_set_pos(touch_area, 110, 10);
    lv_obj_set_style_bg_opa(touch_area, LV_OPA_TRANSP, 0); 
    lv_obj_set_style_border_width(touch_area, 2, 0); 
    lv_obj_set_style_border_color(touch_area, lv_color_hex(0x888888), 0);
    lv_obj_set_style_pad_all(touch_area, 0, 0);
    lv_obj_remove_flag(touch_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(touch_area, draw_area_cb, LV_EVENT_ALL, NULL);

    // Canvas pour le rendu graphique
    canvas = lv_canvas_create(touch_area);
    lv_canvas_set_buffer(canvas, canvas_buf, MATRIX_WIDTH, MATRIX_HEIGHT, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(canvas, 0, 0); 
    lv_obj_remove_flag(canvas, LV_OBJ_FLAG_CLICKABLE); 
    lv_canvas_fill_bg(canvas, lv_color_hex(0x222222), LV_OPA_COVER);
    lv_obj_set_style_border_width(canvas, 0, 0);
    
    // Zoom/Mise à l'échelle du canvas
    lv_obj_set_style_transform_scale(canvas, SCALE_FACTOR * 256, 0);
    lv_obj_set_style_transform_pivot_x(canvas, 0, 0);
    lv_obj_set_style_transform_pivot_y(canvas, 0, 0);

    // --- Configuration du panneau d'outils latéral ---
    lv_obj_t * label;
    int left_col_x = 10;

    lv_obj_t * btn_back = lv_button_create(screen_app);
    lv_obj_set_size(btn_back, 90, 30); lv_obj_set_pos(btn_back, left_col_x, 5);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(0x444444), 0);
    lv_obj_add_event_cb(btn_back, back_to_menu_cb, LV_EVENT_CLICKED, NULL);
    label = lv_label_create(btn_back); lv_label_set_text(label, "< Retour"); lv_obj_center(label);

    /* Outils : Épaisseur Pinceau */
    btn_s1 = lv_button_create(screen_app);
    lv_obj_set_size(btn_s1, 90, 25); lv_obj_set_pos(btn_s1, left_col_x, 40);
    lv_obj_add_flag(btn_s1, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_s1, btn_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)1);
    label = lv_label_create(btn_s1); lv_label_set_text(label, "Pinceau 1"); lv_obj_center(label);
    tool_btns[0] = btn_s1;

    btn_s2 = lv_button_create(screen_app);
    lv_obj_set_size(btn_s2, 90, 25); lv_obj_set_pos(btn_s2, left_col_x, 70);
    lv_obj_add_flag(btn_s2, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_s2, btn_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)2);
    label = lv_label_create(btn_s2); lv_label_set_text(label, "Pinceau 2"); lv_obj_center(label);
    tool_btns[1] = btn_s2;

    btn_s3 = lv_button_create(screen_app);
    lv_obj_set_size(btn_s3, 90, 25); lv_obj_set_pos(btn_s3, left_col_x, 100);
    lv_obj_add_flag(btn_s3, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_s3, btn_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)3);
    label = lv_label_create(btn_s3); lv_label_set_text(label, "Pinceau 3"); lv_obj_center(label);
    tool_btns[2] = btn_s3;

    btn_fill = lv_button_create(screen_app);
    lv_obj_set_size(btn_fill, 90, 25); lv_obj_set_pos(btn_fill, left_col_x, 130); 
    lv_obj_set_style_bg_color(btn_fill, lv_color_hex(0x0066CC), 0);
    lv_obj_add_event_cb(btn_fill, btn_fill_cb, LV_EVENT_CLICKED, NULL);
    label = lv_label_create(btn_fill); lv_label_set_text(label, "Remplir"); lv_obj_center(label);

    /* Outils : Taille Formes */
    btn_shape_s1 = lv_button_create(screen_app);
    lv_obj_set_size(btn_shape_s1, 28, 25); lv_obj_set_pos(btn_shape_s1, left_col_x, 40);
    lv_obj_add_flag(btn_shape_s1, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_shape_s1, btn_shape_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)1);
    label = lv_label_create(btn_shape_s1); lv_label_set_text(label, "P"); lv_obj_center(label);
    shape_size_btns[0] = btn_shape_s1;

    btn_shape_s2 = lv_button_create(screen_app);
    lv_obj_set_size(btn_shape_s2, 28, 25); lv_obj_set_pos(btn_shape_s2, left_col_x + 31, 40);
    lv_obj_add_flag(btn_shape_s2, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_shape_s2, btn_shape_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)2);
    label = lv_label_create(btn_shape_s2); lv_label_set_text(label, "M"); lv_obj_center(label);
    shape_size_btns[1] = btn_shape_s2;

    btn_shape_s3 = lv_button_create(screen_app);
    lv_obj_set_size(btn_shape_s3, 28, 25); lv_obj_set_pos(btn_shape_s3, left_col_x + 62, 40);
    lv_obj_add_flag(btn_shape_s3, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_shape_s3, btn_shape_size_cb, LV_EVENT_CLICKED, (void*)(intptr_t)3);
    label = lv_label_create(btn_shape_s3); lv_label_set_text(label, "G"); lv_obj_center(label);
    shape_size_btns[2] = btn_shape_s3;

    /* Outils : Formes */
    btn_rect = lv_button_create(screen_app);
    lv_obj_set_size(btn_rect, 90, 25); lv_obj_set_pos(btn_rect, left_col_x, 70);
    lv_obj_add_flag(btn_rect, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_rect, btn_shape_cb, LV_EVENT_CLICKED, (void*)(intptr_t)1);
    label = lv_label_create(btn_rect); lv_label_set_text(label, "Carre"); lv_obj_center(label);
    shape_btns[0] = btn_rect;

    btn_circle = lv_button_create(screen_app);
    lv_obj_set_size(btn_circle, 90, 25); lv_obj_set_pos(btn_circle, left_col_x, 100);
    lv_obj_add_flag(btn_circle, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_circle, btn_shape_cb, LV_EVENT_CLICKED, (void*)(intptr_t)2);
    label = lv_label_create(btn_circle); lv_label_set_text(label, "Cercle"); lv_obj_center(label);
    shape_btns[1] = btn_circle;

    btn_triangle = lv_button_create(screen_app);
    lv_obj_set_size(btn_triangle, 90, 25); lv_obj_set_pos(btn_triangle, left_col_x, 130);
    lv_obj_add_flag(btn_triangle, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_triangle, btn_shape_cb, LV_EVENT_CLICKED, (void*)(intptr_t)3);
    label = lv_label_create(btn_triangle); lv_label_set_text(label, "Triangle"); lv_obj_center(label);
    shape_btns[2] = btn_triangle;

    btn_cross = lv_button_create(screen_app);
    lv_obj_set_size(btn_cross, 90, 25); lv_obj_set_pos(btn_cross, left_col_x, 160);
    lv_obj_add_flag(btn_cross, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn_cross, btn_shape_cb, LV_EVENT_CLICKED, (void*)(intptr_t)4);
    label = lv_label_create(btn_cross); lv_label_set_text(label, "Croix"); lv_obj_center(label);
    shape_btns[3] = btn_cross;

    /* Actions Globales (Effacer/Annuler) */
    lv_obj_t * btn_clear = lv_button_create(screen_app);
    lv_obj_set_size(btn_clear, 90, 30); lv_obj_set_pos(btn_clear, left_col_x, 190); 
    lv_obj_set_style_bg_color(btn_clear, lv_color_hex(0x880000), 0);
    lv_obj_add_event_cb(btn_clear, btn_clear_cb, LV_EVENT_CLICKED, NULL);
    label = lv_label_create(btn_clear); lv_label_set_text(label, "Effacer"); lv_obj_center(label);

    lv_obj_t * btn_undo = lv_button_create(screen_app);
    lv_obj_set_size(btn_undo, 90, 30); lv_obj_set_pos(btn_undo, left_col_x, 225); 
    lv_obj_set_style_bg_color(btn_undo, lv_color_hex(0x555555), 0);
    lv_obj_add_event_cb(btn_undo, btn_undo_cb, LV_EVENT_CLICKED, NULL);
    label = lv_label_create(btn_undo); lv_label_set_text(label, "Annuler"); lv_obj_center(label);

    /* Palette de couleurs */
    int btn_y = 195; 
    int start_x = 110;
    int spacing = 40;

    create_color_btn(0, start_x + (spacing * 0), btn_y, 0x222222, 0); 
    create_color_btn(1, start_x + (spacing * 1), btn_y, 0xFF0000, 1); 
    create_color_btn(2, start_x + (spacing * 2), btn_y, 0x00FF00, 2); 
    create_color_btn(3, start_x + (spacing * 3), btn_y, 0x0000FF, 4); 
    create_color_btn(4, start_x + (spacing * 4), btn_y, 0xFFFF00, 3); 
    create_color_btn(5, start_x + (spacing * 5), btn_y, 0x00FFFF, 6); 
    create_color_btn(6, start_x + (spacing * 6), btn_y, 0xFF00FF, 5); 
    create_color_btn(7, start_x + (spacing * 7), btn_y, 0xFFFFFF, 7); 

    // États par défaut (Pinceau 1, forme carrée, couleur blanche)
    lv_obj_add_state(btn_s1, LV_STATE_CHECKED);
    lv_obj_add_state(btn_shape_s1, LV_STATE_CHECKED);
    lv_obj_add_state(btn_rect, LV_STATE_CHECKED);
    lv_obj_add_state(color_btns[7], LV_STATE_CHECKED);
}

/**
 * @brief Configure les broches (GPIO) liées à la matrice en sortie.
 */
void initHub75Pins() {
    pinMode(PIN_R1, OUTPUT); pinMode(PIN_G1, OUTPUT); pinMode(PIN_B1, OUTPUT);
    pinMode(PIN_R2, OUTPUT); pinMode(PIN_G2, OUTPUT); pinMode(PIN_B2, OUTPUT);
    pinMode(PIN_A, OUTPUT);  pinMode(PIN_B, OUTPUT);  pinMode(PIN_C, OUTPUT); pinMode(PIN_D, OUTPUT);
    pinMode(PIN_CLK, OUTPUT); pinMode(PIN_LAT, OUTPUT); pinMode(PIN_OE, OUTPUT);
    
    // Initialise l'affichage éteint, horloge et latch désactivés
    digitalWrite(PIN_OE, HIGH); digitalWrite(PIN_LAT, LOW); digitalWrite(PIN_CLK, LOW);
}

/**
 * @brief Tâche FreeRTOS dédiée au rafraîchissement matériel de la matrice (Driver HUB75).
 * Ce code exécute un multiplexage ligne par ligne en boucle infinie (bit-banging).
 * * @param pvParameters Paramètres de la tâche FreeRTOS (non utilisé ici).
 */
void MatrixRefreshTask(void *pvParameters) {
    initHub75Pins();
    
    // Buffers locaux pour traiter une ligne à la fois (évite de bloquer le mutex trop longtemps)
    uint8_t row_r1[MATRIX_WIDTH], row_g1[MATRIX_WIDTH], row_b1[MATRIX_WIDTH];
    uint8_t row_r2[MATRIX_WIDTH], row_g2[MATRIX_WIDTH], row_b2[MATRIX_WIDTH];

    while (1) {
        // Le panneau de 32 lignes est géré en 16 passes (scan 1/16, pilote le haut et le bas simultanément)
        for(uint8_t row = 0; row < 16; row++) {
            
            // Verrouille la mémoire vidéo uniquement pendant la copie de la ligne courante
            if(xSemaphoreTake(fb_mutex, portMAX_DELAY) == pdTRUE) {
                for(uint8_t col = 0; col < MATRIX_WIDTH; col++) {
                    uint8_t inv_col = 63 - col; // Inversion horizontale matérielle de la dalle
                    
                    // Données pour la moitié haute de l'écran (lignes 0 à 15)
                    row_r1[col] = framebuffer_R[inv_col][31 - row]; 
                    row_g1[col] = framebuffer_G[inv_col][31 - row]; 
                    row_b1[col] = framebuffer_B[inv_col][31 - row];
                    
                    // Données pour la moitié basse de l'écran (lignes 16 à 31)
                    row_r2[col] = framebuffer_R[inv_col][15 - row]; 
                    row_g2[col] = framebuffer_G[inv_col][15 - row]; 
                    row_b2[col] = framebuffer_B[inv_col][15 - row];
                }
                xSemaphoreGive(fb_mutex);
            }

            // Coupe l'affichage (Output Enable) le temps de changer d'adresse
            digitalWrite(PIN_OE, HIGH);
            
            // Sélectionne l'adresse de la ligne via les signaux ABCD
            digitalWrite(PIN_A, row & 0x01); 
            digitalWrite(PIN_B, row & 0x02); 
            digitalWrite(PIN_C, row & 0x04); 
            digitalWrite(PIN_D, row & 0x08);

            // Shift out (décalage) des pixels (64 colonnes) dans les registres du panneau
            for(uint8_t col = 0; col < MATRIX_WIDTH; col++) {
                digitalWrite(PIN_R1, row_r1[col]); digitalWrite(PIN_G1, row_g1[col]); digitalWrite(PIN_B1, row_b1[col]);
                digitalWrite(PIN_R2, row_r2[col]); digitalWrite(PIN_G2, row_g2[col]); digitalWrite(PIN_B2, row_b2[col]);
                digitalWrite(PIN_CLK, HIGH); digitalWrite(PIN_CLK, LOW);
            }
            
            // Latch (verrouillage) des données envoyées et réactivation de l'affichage
            digitalWrite(PIN_LAT, HIGH); digitalWrite(PIN_LAT, LOW); digitalWrite(PIN_OE, LOW);
            
            // Temps de maintien de la ligne allumée (luminosité)
            delayMicroseconds(50); 
        }
        
        // Petite pause entre chaque rafraîchissement complet d'image pour laisser du temps CPU aux autres tâches
        digitalWrite(PIN_OE, HIGH); 
        vTaskDelay(pdMS_TO_TICKS(10)); 
    }
}

/**
 * @brief Fonction de configuration principale (Setup Arduino)
 */
void mySetup()
{
    // Création du mutex pour synchroniser la matrice et l'interface utilisateur (UI)
    fb_mutex = xSemaphoreCreateMutex();
    if (fb_mutex == NULL) {
        while(1); // Arrêt si le mutex n'a pas pu être créé (Manque de RAM)
    }

    testLvgl(); // Initialise l'interface LVGL

    // Lancement de la tâche système gérant l'écran LED (sur un core spécifique si multi-core, ou géré par FreeRTOS)
    xTaskCreate(
        MatrixRefreshTask,   // Fonction de la tâche
        "MatrixRefresh",     // Nom (pour le débuggage)
        1024,                // Taille de la pile allouée
        NULL,                // Paramètres passés à la tâche
        3,                   // Priorité élevée (critique pour éviter le scintillement)
        &MatrixTaskHandle    // Handler
    );
}

void loop()
{
    // La boucle principale peut rester vide si LVGL est géré ailleurs (via timers FreeRTOS)
}

/**
 * @brief Tâche secondaire d'exemple/attente
 */
void myTask(void *pvParameters)
{
  while (1)
  {
    vTaskDelay(pdMS_TO_TICKS(1000)); 
  }
}
#endif