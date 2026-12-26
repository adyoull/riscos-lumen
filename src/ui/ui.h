/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* Lumen's desktop front end: the declarations its parts share.
   Block layouts are from the PRMs (2026 Reader Edition); page numbers are
   given where a layout is used. */
#ifndef LUMEN_UI_H
#define LUMEN_UI_H
#include "catalog.h"
#include "library.h"
#include "recipe.h"
#include "plugins.h"
#include "prefs.h"
#include "lens.h"

#define APP_NAME "Lumen"
#ifndef LUMEN_VERSION
#define LUMEN_VERSION "0.0.0"
#define LUMEN_DATE "-"
#endif

/* Wimp_Poll reason codes. */
enum
{
  Null_Reason = 0, Redraw_Window_Request = 1, Open_Window_Request = 2,
  Close_Window_Request = 3, Pointer_Leaving = 4, Pointer_Entering = 5,
  Mouse_Click = 6, User_Drag_Box = 7, Key_Pressed = 8, Menu_Selection = 9,
  Scroll_Request = 10, Lose_Caret = 11, Gain_Caret = 12,
  User_Message = 17, User_Message_Recorded = 18, User_Message_Acknowledge = 19
};

/* Messages. */
#define Message_Quit 0
#define Message_DataSave 1
#define Message_DataLoad 3
#define Message_DataLoadAck 4
#define Message_DataOpen 5
#define Message_ModeChange 0x400C1
#define Message_HelpRequest 0x502
#define Message_HelpReply 0x503

enum { Button_Adjust = 1, Button_Menu = 2, Button_Select = 4 };
#define TASK_WORD 0x4B534154          /* "TASK" */

/* Key codes (Wimp_Poll 8, +24). */
#define KEY_LEFT 0x18C
#define KEY_RIGHT 0x18D
#define KEY_DOWN 0x18E
#define KEY_UP 0x18F
#define KEY_PAGEDOWN 0x19E
#define KEY_PAGEUP 0x19F
#define KEY_HOME 0x1E
#define KEY_END 0x1AB
#define KEY_ESCAPE 0x1B
#define KEY_TAB_KEY 0x18A                 /* Tab (and with Shift) */
#define KEY_SHIFT_TAB 0x19A
#define KEY_CTRL_A 0x01
#define KEY_RETURN 0x0D

/* --- app.c: the task, its icon bar icon, the poll dispatch */
/* 0 started; 1 failed; 2 another Lumen is running (told to open its window). */
int app_init (const char *library_path, const char *start_file);
/* A photo to show: double-clicked, or Lumen started with it. In the
   library already: opened in the Viewer; otherwise imported, then opened. */
void app_open_file (const char *path);

/* File types (filetypes.c): which double-clicks open in Lumen. */
void filetypes_setup (void);           /* at start, and when the plug-ins change */
int filetypes_claims (int type, const char *path);   /* a Message_DataOpen for Lumen? */
int filetypes_count (void);
const char *filetypes_label (int i);
int filetypes_type (int i);
int filetypes_ticked (int i);
int filetypes_mode (void);             /* OPEN_* (prefs.h) */
int filetypes_data (void);
/* File types item: 0-2 the three choices, 3... the types, then Data. */
void filetypes_select (int item);
/* Watched folders: look through them now; when to wake next (0: no need). */
void app_watch_now (void);
int app_poll_wake (unsigned *when);   /* app_next_wake, or a slideshow's next photo if sooner */
int app_next_wake (unsigned *when);
int app_has_focus (void);
void app_keep_prefs (const prefs *p);
int app_background_wait (unsigned *when);
/* The task handle of another Lumen already running, 0 if none. */
int app_other_instance (void);
/* Handles one Wimp_Poll event. Returns 1 to quit. */
int app_event (int reason, int *block, int sender);
/* Background work waiting (null events wanted). */
int app_busy (void);
void app_quit (void);
void app_report (const char *msg);
void app_inform (const char *msg);   /* news, not a problem */
/* Choices' Discard: removes the library's previews and says how many. */
void app_discard_previews (void);
/* The scratch cache (Choices): what it holds (bytes, and photos), and emptying it. */
long long app_scratch_used (int *photos);
void app_discard_scratch (void);
int app_confirm (const char *msg, const char *button);   /* 1: the button was chosen */
unsigned app_now (void);               /* centiseconds */
library *app_library (void);
int app_task (void);
int app_find_task (const char *name);  /* a task by its name (not Lumen): its handle, or 0 */
int app_show_version (cat_id v);       /* opens it in the Viewer (its project in the Browser); 0 on success */

/* --- geomap.c: photos on maps (RiscOSM), by the GeoData messages
   (core/geodata.h). Lumen offers the library's photos with a place as a
   dataset map programs can search, sends photos to be shown (Show on
   map), hands over their files, and opens a photo when its pin is
   Ctrl-clicked. */
void geomap_start (void);              /* after the Wimp has started; announces the library */
void geomap_stop (void);               /* withdraws it, and removes the files made for maps */
void geomap_library_changed (void);    /* another library, or places found: announced again */
int geomap_message (int *block);       /* a GeoData message: 1 if it was one */
void geomap_show (const cat_id *versions, int n);
/* The same, with a title for the map's window (an album's name, say). */
void geomap_show_named (const cat_id *versions, int n, const char *title);
void geomap_bounced (int *block);      /* a message of ours came back unanswered */
int geomap_busy (void);
void geomap_idle (unsigned now, unsigned deadline);   /* now: the time (app_now) */
/* Opens a file in !Lumen ("!Help", "Guide.index/html") with Filer_Run; the
   guide needs a web browser, and says so if there isn't one. */
void app_open_doc (const char *leaf);
/* Lumen's Choices (prefs.h), read at start from <Choices$Write>.Lumen.Choices. */
void app_load_prefs (void);
/* A file of Lumen's own beside its Choices (<Choices$Write>.Lumen.<leaf>). */
void app_choices_file (char *out, size_t n, const char *leaf);
const prefs *app_prefs (void);
/* The Browser's order: CAT_ORDER_* and reversed (kept in Choices). */
void app_set_order (int order, int reverse);
void app_set_thumb_types (int on);      /* the file type icons on thumbnails, on or off (kept in Choices) */
int app_start_save_drag (int w, const int *box, const char *sprite);   /* a save box's icon: solid (DragASprite) or a box */
int app_solid_drag (void);              /* tests: the last one was solid */
int app_set_prefs (const prefs *p);    /* saves and applies them; 0 on success */
/* Lumen's plug-ins (plugins.h): the list as last read, sorted by name. */
int app_plugins (const plugin_info **list);
void app_plugins_rescan (void);        /* reads the Plugins directory again and puts what is on to work */
int app_has_lens_db (void);            /* the lens plug-in (LumenLens) is there and on */
lens_db *app_lens_db (void);           /* its database, read when first wanted; NULL if none */
void app_plugin_toggle (int k);        /* switches plug-in k on or off */
void app_plugin_remove (int k);        /* asks, then deletes it */
void app_plugin_add (const char *path);   /* a plug-in's directory dropped on Lumen */
int app_is_plugin (const char *path);  /* a directory with a Plugin file */

/* --- draw.c: plotting inside a redraw loop */
void draw_init_mode (void);            /* read eigen factors etc.: at start and after mode changes */
int draw_xeig (void);
int draw_yeig (void);
void draw_rect (int x0, int y0, int x1, int y1, unsigned rgb);   /* rgb is &BBGGRR00 */
void draw_frame (int x0, int y0, int x1, int y1, unsigned rgb);
void draw_round_rect (int x0, int y0, int x1, int y1, int r, unsigned rgb);
void draw_glass (int x0, int y0, int x1, int y1, int r);   /* a see-through dark panel (32bpp; else solid) */
#define GLASS_TEXT_BG 0x26262600u     /* text on glass: the colour its edges blend to */
void draw_star (int cx, int cy, int r, unsigned rgb);
void draw_triangle (int x0, int y0, int x1, int y1, int x2, int y2, unsigned rgb);
void draw_text (int x, int y, const char *s, unsigned fg, unsigned bg);
int draw_text_width (const char *s);
/* A 32bpp sprite (see thumbcache.c) scaled to fit a box, centred across
   and sitting on its bottom edge. out gets the rectangle plotted. */
void draw_sprite_fit (const void *area, const void *sprite, int w, int h,
                      int bx0, int by0, int bx1, int by1, int out[4]);
/* Any shape of box: fitted inside, centred both ways. */
void draw_sprite_rect (const void *area, const void *sprite, int w, int h,
                       int bx0, int by0, int bx1, int by1, int out[4]);
/* Both plot a smoothed copy at the size shown (made on first use, kept
   until draw_forget). Off: OS_SpriteOp's own (pixel-dropping) scaling,
   for pictures that change on every frame, such as while dragging. */
void draw_set_smoothing (int on);
/* Where draw_sprite_rect would put a w x h sprite (0: nowhere); and its
   smoothed copy for that box made now, before the redraw. */
int draw_fit (int w, int h, int bx0, int by0, int bx1, int by1, int out[4]);
void draw_prepare (const void *sprite, int w, int h, int bx0, int by0, int bx1, int by1);
/* One pixel a pixel, bottom left at (x, y). */
void draw_sprite_at (const void *area, const void *sprite, int x, int y);
void draw_sprite_masked (const void *area, const void *sprite, int x, int y);   /* using its mask */
void draw_circle (int cx, int cy, int r, unsigned rgb);
extern const unsigned draw_label_rgb[8];
void draw_label_dot (int cx, int cy, int r, int label);   /* a colour label's dot; 0: an empty ring */
/* A progress donut: a ring ro across with a hole ri across, filled
   clockwise from the top to pct (0-100); pct < 0: a quarter of the ring
   turned spin eighths of a turn (for a job whose progress isn't known). */
void draw_donut (int cx, int cy, int ro, int ri, int pct, int spin, unsigned fg, unsigned track, unsigned bg);
void draw_line (int x0, int y0, int x1, int y1, unsigned rgb);                          /* an outline */
/* A sprite's pixels changed, or it is about to be freed. */
void draw_forget (const void *sprite);

/* --- thumbcache.c: thumbnails as 32bpp sprites, loaded in idle time */
typedef struct
{
  void *area;                          /* a sprite area holding one sprite */
  void *sprite;
  int w, h;
} thumb_sprite;
void thumbcache_init (size_t max_bytes);
/* The sprite, or NULL (then it is queued for loading). */
const thumb_sprite *thumbcache_get (cat_id version, int thumb_ready);
/* Forget a version (its thumbnail changed). */
void thumbcache_drop (cat_id version);
void thumbcache_drop_all (void);       /* all of them (the monitor's profile changed) */
/* Loads queued thumbnails until now() >= deadline. For each one loaded
   calls loaded(version). Returns the number loaded. */
int thumbcache_work (unsigned (*now) (void), unsigned deadline, void (*loaded) (cat_id));
int thumbcache_pending (void);
void thumbcache_clear_queue (void);
/* Builds a sprite from RGB rows: exposed for tests. */
int thumbcache_make_sprite (const unsigned char *rgb, int w, int h, thumb_sprite *out);

/* --- browser.c: the library window */
int browser_create (void);
int browser_window (void);
void browser_open (int *block);        /* Open_Window_Request, or NULL to open centred */
void browser_close (void);
void browser_redraw (int *block);
void browser_click (int *block);
int browser_key (int key);             /* 1 if used */
void browser_reload (void);            /* the list from the catalogue */
void browser_thumb_ready (cat_id version);
void browser_thumb_loaded (cat_id version);
void browser_update_title (void);
void browser_title (char *out, size_t n);
void browser_status (char *out, size_t n);
void browser_place (int *block);       /* inside the main window */
void browser_unplace (void);
void browser_mode_changed (void);

void browser_set_source (const cat_source *src);
const cat_source *browser_source (void);
/* The selected versions (malloc'd; free it). */
int browser_selection (cat_id **ids);
int browser_count (void);
void browser_select_all (int on);
void browser_toggle_select (int i);   /* as Adjust-click on photo i */
int browser_scroll_y (void);          /* its vertical scroll offset now */
int browser_dragging (void);           /* a rubber band being dragged over the photos */
void browser_drag_end (const int *box); /* User_Drag_Box: its box (screen coordinates) */
void browser_set_size (int size);      /* 0 small, 1 medium, 2 large */
int browser_size (void);
void browser_after_change (void);      /* ratings etc. changed: reload and redraw */
int browser_item (int i, cat_item *out);   /* 1 if i is in the list */
int browser_focus (void);
void browser_show_focus (void);       /* scroll the focused photo into view */
void browser_focus_on (int i);         /* select and show item i, alone */
void browser_remove_selection (void);  /* asks, then takes them out of the library */
void viewer_new_version (int keep_look);   /* of the photo shown, then shown */
/* Versions and stacks: on the selection (or the focused photo). */
int browser_new_version (int keep_look);   /* a version of each; the (last) new one's index, or -1 */
void browser_stack (void);             /* the selection into one stack, the focused photo its pick */
void browser_unstack (void);           /* their stacks taken apart */
void browser_make_pick (void);         /* the focused photo becomes its stack's pick */
void browser_toggle_stack (void);      /* the focused photo's stack opened or closed */
int browser_auto_stack (int seconds);  /* the selection (or all shown): how many stacks made */
int browser_badge (int i, int r[4]);   /* tests: a cell's stack badge, screen coordinates */
void browser_removed (const cat_id *ids, int n);   /* the photos left the library */

/* --- viewer.c: one photo and the adjustments panel */
int viewer_create (void);
int viewer_window (void);
int viewer_is_open (void);
void viewer_open (int index);          /* the browser's item index */
void viewer_slideshow (void);          /* the selection (or all shown) full screen, one after another; again: stops */
void viewer_slideshow_stop (void);
int viewer_slideshow_on (void);
int viewer_slideshow_paused (void);
int viewer_slideshow_wake (unsigned *when);   /* Wimp_PollIdle's time: 1 if it wants one */
void viewer_slideshow_tick (void);     /* null events */
const char *viewer_slideshow_note (void);     /* the note on the photo now ("" none) */
/* dupfind.c: Find duplicates (dupes.h), in the background. */
void dupfind_start (void);
int dupfind_busy (void);
int dupfind_progress (void);           /* per cent */
void dupfind_idle (unsigned deadline);
void dupfind_stop (void);
void viewer_show (int index);
/* The photo shown gets a layer: library version id laid over it (Screen,
   to start with), live (layer.h); 0 takes it away. */
void viewer_set_layer (long long id);
long long viewer_layer_id (void);      /* 0 for none (for the tests) */
const char *viewer_layer_line (void);  /* the Overlay group's line (for the tests) */
unsigned viewer_full_pixel (int x, int y);
unsigned viewer_zoom_pixel (int x, int y);   /* the same at 100% (photo pixels) */   /* the finished picture's &BBGGRR (tests; &FFFFFFFF if not finished) */
/* Overlay photo: the two selected, the one clicked last over the other. */
void browser_layer (void);
void viewer_open_window (int *block);
void viewer_place (int *block);        /* inside the main window */
void viewer_unplace (void);
void viewer_close (void);              /* back to the Browser */
void viewer_shutdown (void);           /* the main window closed */
void viewer_list_changed (void);       /* the Browser's list was read again */
void viewer_toggle_retouch (void);   /* R: the Retouch tool */
int viewer_retouching (void);
void viewer_toggle_brush (void);     /* B: the Masks tool */
int viewer_brushing (void);
int viewer_mask_chosen (void);       /* the Masks tool's chosen mask, -1 none (or not on) */
int viewer_mask_showing (void);      /* Show mask: the chosen one in red on the photo */
void viewer_mask_box_part (int k, int r[4]);   /* tests */
void viewer_compare (void);            /* O: the photo shown pinned, the next beside it */
void viewer_compare_pair (int a, int b);   /* Browser indexes: a pinned, b beside it */
int viewer_comparing (void);
cat_id viewer_compared_item (void);    /* the pinned photo, 0 if not comparing */
void browser_compare (void);           /* the two selected side by side, or the focused one with the next */
int viewer_has_photo (void);
int viewer_index (void);               /* the browser index shown, -1 */
void viewer_title (char *out, size_t n);
void viewer_panel_draw (int ox, int oy);   /* the Adjustments tab */
void viewer_panel_click (int *block);
int viewer_panel_wheel (const int *b);  /* Scroll_Request with Ctrl over a slider: 1 if taken */
int viewer_panel_height (void);
void viewer_redraw (int *block);
void viewer_click (int *block);
void viewer_drag_end (void);
int viewer_key (int key);
int viewer_busy (void);
/* The photo shown is still being opened: it comes before everything else. */
int viewer_loading (void);
void viewer_idle (void);
void viewer_undo (void);
void viewer_redo (void);
void viewer_reset_all (void);
void viewer_toggle_before (void);
int viewer_can_undo (void);
int viewer_can_redo (void);
int viewer_before (void);
void viewer_mode_changed (void);
int viewer_proxy_size (int *w, int *h);
const recipe *viewer_recipe (void);
int viewer_shown_size (int *w, int *h);   /* after geometry */
void viewer_button_centre (int k, int *x, int *y);   /* tests */
int viewer_curve_rect (int r[4]);                     /* tests */
int viewer_hsl_swatch (int k, int r[4]);              /* tests: a Colour band's swatch */
int viewer_row_top (int p);                           /* tests: a slider's row (0: not shown) */
int viewer_link_box (int first, const char *name, int *box);   /* tests: a group's header link */
void viewer_slider_point (int p, int *x, int *y);               /* tests: the middle of p's slider */
cat_id viewer_item (void);             /* the photo shown, 0 if closed */
void viewer_reload (cat_id version);   /* its recipe changed from outside */
void viewer_display_changed (void);    /* the monitor's profile or soft-proofing changed */
void viewer_toggle_proof (void);       /* soft-proofing on or off (Y) */
void viewer_toggle_gamut (void);       /* the gamut warning with it */
void viewer_auto_level (void);         /* Straighten from the photo's lines */
void viewer_apply_look (const char *look);
void viewer_look (char *out, size_t n);
void viewer_auto (void);
/* Lens correction (the Lens Correction group, and its menus in menus.c):
   the profile of database lens i for the photo; none; and the camera
   it's scaled for (-1: as the lens was measured). The photo's details,
   for the menus (0 if no photo). */
void viewer_lens_choose (int i);
void viewer_lens_none (void);
void viewer_lens_camera (int c);
int viewer_lens_photo (lens_photo *ph);
const recipe_lens *viewer_lens_profile (void);
void viewer_lens_auto (void);
void viewer_lens_want_info (void);       /* a raw's lens details asked for from the plug-in (the Lens menu) */
/* The Lens and Camera menus (from the group's Lens and Camera links). */
void menus_open_lens_menu (int x, int y, int cameras);
void viewer_toggle_zoom (void);        /* fit, or 100% of the original */
int viewer_zoomed (void);
void viewer_toggle_loupe (void);       /* the loupe on or off */
int viewer_loupe (void);               /* 0 off, else its magnification */
void viewer_set_loupe_mag (int mag);   /* 1, 2 or 4 */              /* 0 fit, 1 loading the full size, 2 at 100% */
void viewer_set (int p, float v);      /* one adjustment, saved */
void viewer_full_parts (int sz[6]);
void viewer_pick_white (void);         /* the white balance eyedropper, on or off */
int viewer_picking (void);
void viewer_rotate (int clockwise);
/* recipe_transform's op: 0 a quarter left, 1 right, 2 flip left to
   right, 3 top to bottom. */
void viewer_transform (int op);
void viewer_crop_start (void);
void viewer_crop_size_text (char *size, size_t sn, char *corners, size_t cn);   /* cropping: "W \xD7 H", "x0, y0 to x1, y1" */
/* View > Pixel values (N): a tip by the pointer with the pixel's place and
   colour, as 0-255, % or linear 0-1. */
enum { PIX_255, PIX_PCT, PIX_LINEAR };
void viewer_toggle_pixel_values (void);
void viewer_set_pixel_format (int fmt);
int viewer_pixel_values (void);         /* on? */
int viewer_pixel_format (void);
int viewer_photo_rect (int r[4]);          /* tests */
int viewer_compare_full_ready (void);       /* tests: Compare at 100%, the pinned photo made */
int viewer_compare_full_at (int x, int y, unsigned *rgb);
int viewer_compare_shown (int *rx, int *ry);
int viewer_pixel_at (int wx, int wy, int *x, int *y, double orig[3], double now[3]);   /* tests */
void viewer_crop_finish (int apply);
void viewer_toggle_crop (void);
int viewer_crop_mode (void);
void viewer_set_crop_shape (int k);    /* Free, Original, Square, 3:2, 4:3, 16:9 */
int viewer_crop_shape (void);
const char *viewer_shape_name (int k);
void viewer_set_grid (int k);          /* None, Thirds, Quarters, Fine */
int viewer_grid (void);
const char *viewer_grid_name (int k);

/* --- mainwin.c: the one main window */
enum { LAYOUT_BROWSER, LAYOUT_SPLIT, LAYOUT_VIEWER };
enum { TAB_LIBRARY, TAB_INFO, TAB_ADJUST };
int mainwin_create (void);
int mainwin_window (void);
int mainwin_inspector (void);
void mainwin_open (int *block);        /* Open_Window_Request, or NULL */
void mainwin_open_child (int *block);  /* the inspector's own */
void mainwin_close (void);
int mainwin_is_open (void);
void mainwin_redraw (int *block);
void mainwin_inspector_redraw (int *block);
void mainwin_click (int *block);
void mainwin_inspector_click (int *block);
int mainwin_info_row_y (const char *label);   /* tests: an Info row's middle, work area */
void mainwin_inspector_scroll (int *b);   /* its Scroll_Request */
int mainwin_key (int key);
void mainwin_mode_changed (void);
int mainwin_mode (void);
void mainwin_set_mode (int m);
void mainwin_cycle_mode (void);
int mainwin_tab (void);
void mainwin_set_tab (int t);
int mainwin_inspector_on (void);
void mainwin_toggle_inspector (void);
void mainwin_toggle_full_screen (void);
int mainwin_full_screen (void);
void mainwin_update_title (void);
void mainwin_set_title (const char *t);
const char *mainwin_title (void);
void mainwin_inspector_changed (void);
void mainwin_inspector_extent (int h);
void mainwin_force_inspector (int x0, int y0, int x1, int y1);
void mainwin_library_changed (void);
void mainwin_info_changed (void);
const char *mainwin_info_text (void);   /* its rows as text, for the tests */
void mainwin_status_changed (void);   /* the bottom bar: counts */
int mainwin_search_icon (void);
/* What a screen point (and icon) is over, for interactive help: MW_TOOLBAR + the button
   (Inspector, Import, New, Browser, Split View, Viewer, Loupe, Export, Full Screen),
   MW_TAB + the tab, or one of the others. */
enum { MW_NONE, MW_SEARCH, MW_GRIP, MW_SIZE, MW_RATING, MW_STATUS, MW_ACTIVITY, MW_TAB, MW_TOOLBAR = MW_TAB + 3 };
int mainwin_status_at (int wx);
void mainwin_tick (void);
/* Styles shown as the pointer goes down the list (menus.c). */
int menus_watching (void);
void menus_idle (void);
void menus_closed (void);
void menus_warning (const int *b);
#define Message_MenuWarning 0x400C0
void viewer_preview_look (const char *look);
int viewer_previewing (void);
#define Message_MenusDeleted 0x400C9
void mainwin_toolbar_button (int k, int r[4]);   /* work area coordinates */
int mainwin_part_at (int x, int y, int icon);        /* the search field's icon handle, -1 */
int mainwin_search_key (int key);      /* a key in the search field; 1 if used */
void mainwin_set_search (const char *text);

/* --- looks.c: copying adjustments between photos, and presets */
void looks_copy_viewer (void);         /* the viewer's look */
void looks_copy_selection (void);      /* the first selected photo's */
const char *looks_clip (void);         /* NULL if nothing copied */
/* Copy adjustments also puts the look on the desktop's clipboard, as text. */
int looks_clipboard_message (int *b);  /* Message_ClaimEntity / DataRequest */
int looks_clipboard_save_ack (int *b); /* 1 if the DataSaveAck was the clipboard's */
int looks_owns_clipboard (void);
/* Gives the selected photos a look (the viewer follows if it shows one). */
void looks_apply_selection (const char *look);
/* Turns or flips the selected photos (or the focused one): op as
   recipe_transform's. */
void looks_turn_selection (int op);
/* The presets, read again (freed by the next call). */
int looks_presets (cat_preset **out);
int looks_save_preset (const char *name);   /* the viewer's look */
void looks_delete_preset (const char *name);
void looks_presets_dir (void);             /* <Choices$Write>.Lumen.Presets, from the prefs' directory */
int looks_preset_dropped (const char *path, int type);   /* 1 if it was a preset file (added) */


/* --- exportbox.c: the Export save box and the queue of exports */
int exportbox_create (void);
int exportbox_window (void);
void exportbox_open (int from_viewer, int x, int y);   /* for the selection, or the viewer's photo */
void exportbox_click (int *block);
int exportbox_key (int key);
int exportbox_dragging (void);
void exportbox_drag_end (void);
void exportbox_save_ack (int *message);
int exportbox_save_to (const char *path);
void exportbox_use_prefs (const prefs *p);   /* the box's starting format, size and quality */
void exportbox_set_name (const char *s);
void exportbox_set_names (const char *s);
void exportbox_set_box (int w, int h);   /* tests */
const char *exportbox_name (void);
int exports_busy (void);
void exports_idle (unsigned deadline);
void exports_status (char *out, size_t n);
int exports_percent (void);            /* the whole queue, 0-100 */

/* --- help.c: interactive help (Message_HelpRequest, PRM p1016) */
void help_request (int *message);
const char *help_text (int window, int icon, int x, int y);   /* "" if none */

/* --- choicewin.c: the Choices window */
int choicewin_create (void);
int choicewin_window (void);
void choicewin_open (void);
void choicewin_click (int *block);
int choicewin_key (int key);
void choicewin_drop (const char *path);
int choicewin_drop_file (const char *path, int icon);   /* a profile, on the Colour tab: 1 if taken */
const char *choicewin_library_text (void);   /* tests */
void choicewin_set_library_text (const char *s);
void choicewin_set_scratch_text (const char *dir, const char *mb);
int choicewin_tab (void);                  /* 0 Library, 1 Export, 2 Previews and scratch */
void choicewin_show_tab (int tab);
void choicewin_redraw (int *block);

/* --- combinebox.c: Combine photos (Selection > Combine photos...) */
int combinebox_create (void);
int combinebox_window (void);
void combinebox_open (void);          /* the two selected photos */
void combinebox_click (int *block);
int combinebox_key (int key);
void combinebox_close_request (void);
int combinebox_busy (void);
void combinebox_idle (unsigned deadline);
int combinebox_percent (void);
void combinebox_status (char *out, size_t n);
void combinebox_quit (void);
const char *combinebox_line (int k);  /* for the tests */
const char *combinebox_hint (void);    /* the blend's hint, for the tests */
void combinebox_set_name (const char *s);
const char *combinebox_output (void);

/* --- stackbox.c: Stack frames (Selection > Stack frames...) */
int stackbox_create (void);
int stackbox_window (void);
void stackbox_open (void);            /* the selected FITS frames as lights */
void stackbox_drop (const char *path);   /* dark frames, or their directory, dropped in it */
void stackbox_click (int *block);
int stackbox_key (int key);
void stackbox_close_request (void);
int stackbox_busy (void);
void stackbox_idle (unsigned deadline);
int stackbox_percent (void);
void stackbox_status (char *out, size_t n);
void stackbox_quit (void);
const char *stackbox_line (int k);    /* for the tests */
void stackbox_set_name (const char *s);
const char *stackbox_output (void);
void stackbox_set_drop_as (int k);   /* for the tests: 0 darks, 1 flats, 2 bias */

/* --- libbox.c: Export library, Import library and Check library */
int libbox_create (void);
int libbox_export_window (void);
int libbox_import_window (void);
int libbox_check_window (void);
/* versions (n < 0: the whole library); what: "The selection" etc.; the
   name offered for the new library. */
void libbox_export_open (const cat_id *ids, int n, const char *what, const char *suggested, int x, int y);
int libbox_export_to (const char *path);
void libbox_import_open (void);
void libbox_import_drop (const char *path);   /* a library's directory dropped on Lumen */
void libbox_check_open (void);
void libbox_click (int *block);
int libbox_key (int win, int key);
void libbox_close_request (int win);
int libbox_dragging (void);
void libbox_drag_end (void);
int libbox_save_ack (int *message);   /* 1 if it was for the Export library box */
int libbox_busy (void);
void libbox_idle (unsigned deadline);
int libbox_percent (void);
void libbox_status (char *out, size_t n);
void libbox_quit (void);
void libbox_set_name (const char *s);  /* tests */
const char *libbox_line (int win, int k);

/* --- plugwin.c: the Add plug-in window, somewhere to drop one */
int plugwin_create (void);
int plugwin_window (void);

/* activity.c: what Lumen is doing (the status area and the Activity
   window) and what it has done (the history, kept in Choices). */
enum { ACT_IMPORT, ACT_THUMBS, ACT_EXPORT, ACT_WATCH, ACT_CHECK, ACT_PROBLEM, ACT_OTHER };
typedef struct
{
  char text[160];
  int pct;                             /* 0-100, or -1 if it can't be known */
} act_job;
void activity_init (void);
void activity_log (int kind, const char *fmt, ...);
void activity_clear (void);
void activity_tick (void);
void activity_thumb_made (void);
void activity_previews_made (int n);
int activity_now (act_job *jobs, int max);
int activity_busy (void);
void activity_status (char *text, size_t n, int *pct, int *busy);
int activity_spin (void);
int activity_watch_info (char *out, size_t n);
int activity_history_count (void);
const char *activity_history (int k, long *when, int *kind);    /* 0 = newest */
void activity_fit (const char *s, int width, char *out, size_t n);
int activitywin_create (void);
int activitywin_window (void);
int activitywin_is_open (void);
void activitywin_open (void);
void activitywin_closed (void);
void activitywin_changed (void);
void activitywin_now_changed (void);
void activitywin_redraw (int *b);
void activitywin_click (int *b);
int activitywin_part_at (int x, int y);

/* printbox.c: the Print box and printing through the printer drivers. */
int printbox_create (void);
int printbox_window (void);
void printbox_open (int from_viewer, int x, int y);
const char *printbox_info (void);
/* datebox.c: the Change date and place window. */
int datebox_create (void);
int datebox_window (void);
int datebox_is_open (void);
void datebox_open (int from_viewer, int x, int y);      /* the selection, or the Viewer's photo */
void datebox_open_ids (const cat_id *ids, int n, int x, int y);
void datebox_click (int *b);
int datebox_key (int key);
void datebox_closed (void);
void datebox_forget (const cat_id *ids, int n);
int datebox_save (void);                                /* tests: Save; -1 if what was typed can't be read */
void datebox_camera (void);                             /* tests: Camera's */
void datebox_set_texts (const char *date, const char *place);   /* tests */
void datebox_set_option (int i, int on);                /* tests: 0 All at this date, 1 No place */
const char *datebox_date_text (void);
const char *datebox_place_text (void);
const char *datebox_note (void);
int datebox_parse_date (const char *s, char out[20]);
int datebox_parse_place (const char *s, int *lat, int *lon);

/* tagbox.c: the Caption and keywords window. */
int tagbox_create (void);
int tagbox_window (void);
int tagbox_is_open (void);
void tagbox_open (int from_viewer, int x, int y);       /* the selection, or the Viewer's photo */
void tagbox_open_ids (const cat_id *ids, int n, int x, int y);
void tagbox_click (int *b);
int tagbox_key (int key);
void tagbox_closed (void);
void tagbox_forget (const cat_id *ids, int n);   /* photos removed: closes if they were its own */
void tagbox_add_keyword (const char *kw);               /* chosen from the keyword menu */
const char *tagbox_caption_text (void);
const char *tagbox_keywords_text (void);
const char *tagbox_note (void);
void tagbox_set_texts (const char *caption, const char *keywords);
/* smartbox.c: the Smart album window (album 0: a new one). */
int smartbox_create (void);
int smartbox_window (void);
int smartbox_is_open (void);
void smartbox_open (cat_id album, int x, int y);
void smartbox_click (int *b);
int smartbox_key (int key);
void smartbox_closed (void);
const char *smartbox_note (void);
void smartbox_set_texts (const char *name, const char *words, const char *from, const char *to);
void printbox_click (int *b);
int printbox_key (int key);
int printbox_busy (void);
void printbox_idle (unsigned deadline);
int printbox_percent (void);
void printbox_status (char *out, size_t n);
void printbox_quit (void);             /* Lumen quitting: a job being prepared goes */
/* Where a pw x ph photo goes on the printable area a (millipoints): its
   printed size (as placed) and whether it is turned a quarter. mode: 0 fit
   the page, 1 fill it, 2 at most w_cm x h_cm. */
/* The cells of a page (tests): per (1, 2, 4, 6, 9, or 0 for as many w x h
   cm cells as fit), gap and name strip in millipoints; how many. */
int print_grid (const int a[4], int per, double w_cm, double h_cm, int gap, int strip, int may_turn, int cells[][4],
                int max);
void print_place (int pw, int ph, const int a[4], int mode, double w_cm, double h_cm, int may_turn, int *out_w,
                  int *out_h, int *turned);
void plugwin_open (void);
void plugwin_click (int *block);

/* --- menus.c */
void menus_init (void);
void menus_open_window_menu (int x, int y);
void menus_open_iconbar_menu (int x);
void menus_open_viewer_menu (int x, int y);
void menus_open_presets_menu (int x, int y);
void menus_open_new_menu (int x, int y);
void menus_open_rating_menu (int x, int y);
void menus_open_group_menu (int x, int y, int kind, cat_id id);   /* a project or album in the Library tab */
void menus_open_keyword_menu (int x, int y);   /* the keywords in use, for the Caption and keywords window */
int menus_selection (const int *choice);   /* 1: quit */
/* Help for the menu item under the pointer, NULL if window isn't one of Lumen's menus. */
const char *menus_help (int window, int icon);

#endif
