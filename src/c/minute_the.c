#include <pebble.h>

static Window *window;
static Window *timer_window;
static Window *confirm_window;
static TextLayer *confirm_stop_layer;
static TextLayer *confirm_continue_layer;
static Layer *confirm_bar_layer;
static Layer *confirm_cup_layer;
static bool confirm_open;
static bool confirm_exit_app;
static MenuLayer *menu_layer;
static TextLayer *name_layer;
static Layer *progress_layer;
static Layer *cup_layer;
static AppTimer *steam_timer;
static bool steam_running;
static uint8_t steam_phase;
static Layer *separator_layer;
static TextLayer *clock_layer;
#ifdef PBL_ROUND
static Layer *clock_top_layer;
#endif
static TextLayer *duration_layer;
static TextLayer *temperature_layer;
static char temperature_buf[40];
static char remaining_buf[16];
static char ready_buf[32];
static bool showing_ready;
static char clock_buf[16];
static char duration_buf[16];
static time_t start_s;
static int prev_s;
static int duration_offset_s;

static Layer *toast_layer;
static AppTimer *toast_timer;
static char toast_buf[16];
static bool toast_visible;
static int toast_delta_s;

static int num_entries;
static int selected_entry;
static int bar_width;
static int bar_total;

static int saved_current;


#define STORAGE_VERSION 2

#define STORE_BASE 123400000
#define STORE_VERSION 1 + STORE_BASE
#define STORE_CURRENT 2 + STORE_BASE
#define STORE_SIZE 3 + STORE_BASE
#define STORE_ENTRY 4 + STORE_BASE

#define PROGRESS_MARGIN 3
#define MAX_ENTRIES 15

/* Declared early: the session functions below need the tea durations. */
typedef struct tea_entry {
  uint8_t quarts_low;
  uint8_t quarts_high;
  char name[20];
  char content[30];
} __attribute__((__packed__)) tea_entry;

tea_entry entries[MAX_ENTRIES];

#define STORE_THEME (STORE_BASE + 100)

static bool light_theme;
#define STORE_SOUND (STORE_BASE + 101)
static bool sound_enabled;
static bool steam_enabled;
#define STORE_STEAM (STORE_BASE + 103)

#define STORE_SESSION (STORE_BASE + 102)
#define STORE_FAHRENHEIT (STORE_BASE + 104)
/* Round watches: the timer as a ring around the screen (1) or the bar (0). */
#define STORE_RING (STORE_BASE + 105)
static bool fahrenheit;
/* Ring timer: on round screens only, chosen in the settings. */
static bool ring_setting = true;
/* The layout of the open timer: a setting changed meanwhile waits for the
   next opening, so that the screen never mixes both layouts. */
static bool ring_active;
#ifdef PBL_ROUND
#define RING_MODE() (ring_active)
#else
#define RING_MODE() (false)
#endif
/* The cup is drawn smaller around the ring timer (percent). */
static int cup_scale = 100;
/* Ring resolution: the ring is redrawn at most this many times. */
#define RING_STEPS 120
#define RING_WIDTH 14

/* A finished brew older than this is not reopened at launch (seconds). */
#define STALE_SESSION_S (30 * 60)

typedef struct __attribute__((__packed__)) brew_session {
  uint8_t version;
  uint8_t tea_index;
  time_t start_s;
  int16_t duration_offset_s;
} brew_session;

/* Wakeups can't be scheduled closer than this to now (seconds). */
#define WAKEUP_MIN_DELAY_S 30
/* How many one-minute shifts to try if another app already uses that minute. */
#define WAKEUP_MAX_TRIES 3

/* True when the watch relaunched the app at the end of a brew. */
static bool launched_by_wakeup;

/* Ask the watch to relaunch the app at the end of the current brew,
   so the user is alerted even if the app was closed meanwhile. */
static void schedule_brew_end_wakeup(void)
{
  /* The app only ever uses one wakeup: drop the previous one first. */
  wakeup_cancel_all();

  int total_s = entries[selected_entry].quarts_high * 15 + duration_offset_s;
  if(total_s <= 0) {
    total_s = 15;
  }
  time_t end_s = start_s + total_s;

  /* Too close (or already over): the open app alerts by itself. */
  if(end_s - time(NULL) < WAKEUP_MIN_DELAY_S) {
    return;
  }

  for(int i = 0; i < WAKEUP_MAX_TRIES; ++i) {
    WakeupId id = wakeup_schedule(end_s + i * 60, 0, true);
    if(id >= 0) {
      return;
    }
    if(id != E_RANGE) {
      /* E_RANGE = minute already taken; other errors won't improve. */
      APP_LOG(APP_LOG_LEVEL_WARNING, "Wakeup not scheduled: %d", (int)id);
      return;
    }
  }
  APP_LOG(APP_LOG_LEVEL_WARNING, "Wakeup not scheduled: no free minute");
}

static void save_session(void)
{
  brew_session session = {
    .version = 2,
    .tea_index = (uint8_t)selected_entry,
    .start_s = start_s,
    .duration_offset_s = (int16_t)duration_offset_s
  };
  persist_write_data(STORE_SESSION, &session, sizeof(session));

  /* Every change of start or duration moves the end-of-brew wakeup. */
  schedule_brew_end_wakeup();
}

static bool load_session(void)
{
  brew_session session;
  int size = persist_get_size(STORE_SESSION);
  if(size <= 0) {
    return false;
  }
  if(persist_read_data(STORE_SESSION, &session, sizeof(session)) < 6) {
    return false;
  }
  if(session.tea_index != selected_entry) {
    return false;
  }
  if(session.version == 2 && size == (int)sizeof(session)) {
    duration_offset_s = session.duration_offset_s;
  } else {
    duration_offset_s = 0;
  }

  start_s = session.start_s;
  return true;
}

static bool restore_saved_session(void)
{
  brew_session session;
  if(!persist_exists(STORE_SESSION)) {
    return false;
  }

  int size = persist_get_size(STORE_SESSION);
  int bytes = persist_read_data(STORE_SESSION, &session, sizeof(session));
  if(bytes < 6 || session.tea_index >= num_entries
      || session.start_s <= 0 || session.start_s > time(NULL)) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "Invalid saved brewing session");
    persist_delete(STORE_SESSION);
    wakeup_cancel_all();
    return false;
  }

  int offset_s = 0;
  if(session.version == 2 && size == (int)sizeof(session)) {
    offset_s = session.duration_offset_s;
  }

  /* End of brewing = start + tea duration + manual adjustment.
     No extra timestamp needed: it is computed from saved data. */
  int total_s = entries[session.tea_index].quarts_high * 15 + offset_s;
  if(total_s <= 0) {
    total_s = 15;
  }
  time_t end_s = session.start_s + total_s;

  /* A brew that ended long ago is useless: show the tea list instead. */
  if(time(NULL) - end_s > STALE_SESSION_S) {
    APP_LOG(APP_LOG_LEVEL_INFO, "Stale brewing session discarded");
    saved_current = session.tea_index;
    persist_delete(STORE_SESSION);
    wakeup_cancel_all();
    return false;
  }

  selected_entry = session.tea_index;
  start_s = session.start_s;
  duration_offset_s = offset_s;
  return true;
}

static void clear_session(void)
{
  persist_delete(STORE_SESSION);
  /* Brew stopped by the user: no alert should come later. */
  wakeup_cancel_all();
}

static GColor theme_background(void) {
  return light_theme ? GColorWhite : GColorBlack;
}

static GColor theme_foreground(void) {
  return light_theme ? GColorBlack : GColorWhite;
}

#define STORE_COLOR_BASE (STORE_BASE + 200)
static uint8_t tea_colors[MAX_ENTRIES];

/* Recommended temperature in °C, one int per tea: low | high << 8.
   A low of 0 means none; a high of 0 means a single value. */
#define STORE_TEMP_BASE (STORE_BASE + 300)
static uint8_t tea_temp_low[MAX_ENTRIES];
static uint8_t tea_temp_high[MAX_ENTRIES];

static int temperature_unit(int celsius)
{
  return fahrenheit ? (celsius * 18 + 5) / 10 + 32 : celsius;
}

/* "80-85 °C", "185 °F", or an empty text when the tea has none. */
static void format_temperature(int idx, char *buf, size_t size)
{
  int low = tea_temp_low[idx];
  int high = tea_temp_high[idx];
  const char *unit = fahrenheit ? "\xc2\xb0""F" : "\xc2\xb0""C";

  if(low == 0) {
    buf[0] = '\0';
  } else if(high == 0 || high == low) {
    snprintf(buf, size, "%d %s", temperature_unit(low), unit);
  } else {
    snprintf(buf, size, "%d-%d %s",
      temperature_unit(low), temperature_unit(high), unit);
  }
}

/* The line under the bar: Gothic 24, or 18 when the text is too wide. */
static void set_bottom_line(const char *text)
{
  if(!temperature_layer) {
    return;
  }
  GRect frame = layer_get_frame(text_layer_get_layer(temperature_layer));
  GFont font = fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  GSize size = graphics_text_layout_get_content_size(text, font,
    GRect(0, 0, 400, frame.size.h), GTextOverflowModeWordWrap,
    GTextAlignmentCenter);
  if(size.w > frame.size.w) {
    font = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  }
  text_layer_set_font(temperature_layer, font);
  text_layer_set_text(temperature_layer, text);
}

/* Under the bar while brewing: "97 °C • 7 min", or "7 min" alone. */
static void update_temperature_text(void)
{
  if(temperature_layer && !showing_ready) {
    char temp[16];
    format_temperature(selected_entry, temp, sizeof(temp));
    if(temp[0]) {
      snprintf(temperature_buf, sizeof(temperature_buf), "%s \xe2\x80\xa2 %s",
               temp, duration_buf);
    } else {
      snprintf(temperature_buf, sizeof(temperature_buf), "%s", duration_buf);
    }
    set_bottom_line(temperature_buf);
  }
}

typedef struct ready_text {
  const char *lang;
  const char *now;
  const char *since; /* %d: minutes since the tea was ready */
  const char *ago;   /* ring timer, under "Ready": %d minutes */
} ready_text;

static const ready_text *ready_get_text(void)
{
  static const ready_text texts[] = {
    {"en", "Ready", "Ready %d min ago", "%d min ago"},
    {"fr", "Prêt", "Prêt depuis %d min", "depuis %d min"},
    {"de", "Fertig", "Fertig seit %d Min.", "seit %d Min."},
    {"es", "Listo", "Listo hace %d min", "hace %d min"},
    {"it", "Pronto", "Pronto da %d min", "da %d min"},
    {"pt", "Pronto", "Pronto há %d min", "há %d min"}
  };

  const char *locale = i18n_get_system_locale();
  if(locale) {
    for(size_t i = 0; i < ARRAY_LENGTH(texts); ++i) {
      if(strncmp(locale, texts[i].lang, 2) == 0) {
        return &texts[i];
      }
    }
  }
  return &texts[0];
}

/* Under the bar: the temperature while brewing, then "Ready" and how long
   the tea has been waiting. */
static void update_bottom_line(int over_s)
{
  if(over_s < 0) {
    if(showing_ready) {
      showing_ready = false;
      update_temperature_text();
    }
    return;
  }
  const ready_text *text = ready_get_text();
  char line[sizeof(ready_buf)];
  if(RING_MODE()) {
    /* "Ready" is written in the middle; below it, how long it waits. */
    if(over_s < 60) {
      if(showing_ready) {
        showing_ready = false;
        update_temperature_text();
      }
      return;
    }
    snprintf(line, sizeof(line), text->ago, over_s / 60);
  } else if(over_s < 60) {
    snprintf(line, sizeof(line), "%s", text->now);
  } else {
    snprintf(line, sizeof(line), text->since, over_s / 60);
  }
  /* Redraw only when the text changes: once a minute. */
  if(showing_ready && strcmp(line, ready_buf) == 0) {
    return;
  }
  strcpy(ready_buf, line);
  showing_ready = true;
  set_bottom_line(ready_buf);
}

static GColor tea_accent_of(int idx)
{
  switch(tea_colors[idx]) {
    case 0: return GColorWhite;
    case 2: return GColorBlack;
    case 3: return GColorOrange;
    case 4: return GColorYellow;
    default: return GColorBrightGreen;
  }
}

static GColor tea_accent(void)
{
  return tea_accent_of(selected_entry);
}

static GColor tea_clock_foreground(void)
{
  return tea_colors[selected_entry] == 2 ? GColorWhite : GColorBlack;
}

static GColor tea_progress_color(void)
{
  uint8_t color = tea_colors[selected_entry];
  if((color == 0 && light_theme) || (color == 2 && !light_theme)) {
    return theme_foreground();
  }
  return tea_accent();
}

/* Ring timer clock: the tea's color on black; on white, light tea colors
   read badly, so it is written in black. */
static GColor ring_clock_color(void)
{
  return light_theme ? theme_foreground() : tea_progress_color();
}

#ifdef PBL_ROUND
static void clock_top_paint_callback(Layer *layer, GContext *ctx)
{
  graphics_context_set_fill_color(ctx, tea_accent());
  graphics_fill_rect(ctx, layer_get_bounds(layer), 0, GCornerNone);
}
#endif

static void update_tea_colors(void)
{
#ifdef PBL_ROUND
  if(clock_top_layer) {
    layer_mark_dirty(clock_top_layer);
  }
#endif
  if(clock_layer && RING_MODE()) {
    text_layer_set_text_color(clock_layer, ring_clock_color());
  } else if(clock_layer) {
    text_layer_set_background_color(clock_layer, tea_accent());
    text_layer_set_text_color(clock_layer, tea_clock_foreground());
  }
  if(progress_layer) {
    layer_mark_dirty(progress_layer);
  }
  if(cup_layer) {
    layer_mark_dirty(cup_layer);
  }
}

static uint16_t menu_get_num_rows_callback(MenuLayer *menu, uint16_t section_index, void *data)
{
  return num_entries;
}

static int16_t menu_get_cell_height_callback(
    MenuLayer *menu, MenuIndex *cell_index, void *data)
{
  return 70;
}

static void menu_draw_row_callback(GContext *ctx, const Layer *cell_layer,
                                   MenuIndex *cell_index, void *data)
{
  tea_entry *t = entries + cell_index->row;
  GRect bounds = layer_get_bounds(cell_layer);
  bool selected = menu_cell_layer_is_highlighted(cell_layer);

#ifdef PBL_ROUND
  const int text_margin = 40;
  const GTextAlignment text_alignment = GTextAlignmentCenter;
#else
  const int text_margin = 16;
  const GTextAlignment text_alignment = GTextAlignmentLeft;
#endif
  GColor ink = selected ? theme_background() : theme_foreground();
  GFont name_font = fonts_get_system_font(FONT_KEY_GOTHIC_28_BOLD);
  GRect name_rect = GRect(text_margin, 0, bounds.size.w - 2 * text_margin, 35);

  graphics_context_set_fill_color(ctx,
    selected ? theme_foreground() : theme_background());
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);
  graphics_context_set_text_color(ctx, ink);

  /* The tea's banner color, outlined so white and black stay visible. */
  graphics_context_set_fill_color(ctx, tea_accent_of(cell_index->row));
  graphics_context_set_stroke_color(ctx, ink);
  graphics_context_set_stroke_width(ctx, 1);
#ifdef PBL_ROUND
  GSize name_size = graphics_text_layout_get_content_size(t->name, name_font,
    name_rect, GTextOverflowModeTrailingEllipsis, text_alignment);
  GPoint dot = GPoint((bounds.size.w - name_size.w) / 2 - 10, 20);
  graphics_fill_circle(ctx, dot, 5);
  graphics_draw_circle(ctx, dot, 5);
#else
  GRect band = GRect(4, 8, 6, bounds.size.h - 16);
  graphics_fill_rect(ctx, band, 2, GCornersAll);
  graphics_draw_round_rect(ctx, band, 2);
#endif

  graphics_draw_text(ctx, t->name, name_font, name_rect,
    GTextOverflowModeTrailingEllipsis, text_alignment, NULL);

  /* Preparation, then the temperature: "1 tsp, 85 °C". */
  char temp[16];
  char line[sizeof(t->content) + sizeof(temp) + 2];
  format_temperature(cell_index->row, temp, sizeof(temp));
  if(temp[0] && t->content[0]) {
    snprintf(line, sizeof(line), "%s, %s", t->content, temp);
  } else {
    snprintf(line, sizeof(line), "%s", temp[0] ? temp : t->content);
  }

  graphics_draw_text(ctx, line,
    fonts_get_system_font(FONT_KEY_GOTHIC_24),
    GRect(text_margin, 34, bounds.size.w - 2 * text_margin, 32),
    GTextOverflowModeTrailingEllipsis, text_alignment, NULL);
}

static void menu_select_callback(MenuLayer *menu, MenuIndex *cell_index, void *data)
{
  selected_entry = cell_index->row;
  start_s = time(NULL);
  duration_offset_s = 0;
  save_session();

  window_stack_push(timer_window, true);
}

#ifdef PBL_ROUND
/* A point at a fraction of a turn, clockwise from the top. */
static GPoint ring_point(GPoint center, int radius, int32_t angle)
{
  return GPoint(center.x + (sin_lookup(angle) * radius) / TRIG_MAX_RATIO,
                center.y - (cos_lookup(angle) * radius) / TRIG_MAX_RATIO);
}

/* The ring timer: a gauge around the screen, clockwise from the top,
   with a mark every 15 s, longer each minute, and a thick first alert. */
static void ring_paint_callback(Layer *layer, GContext *ctx)
{
  GRect bounds = layer_get_bounds(layer);
  GPoint center = grect_center_point(&bounds);
  int outer = bounds.size.w / 2 - 1;
  int inner = outer - RING_WIDTH;
  int mark_low = entries[selected_entry].quarts_low;
  int mark_high = entries[selected_entry].quarts_high;
  int32_t filled = (TRIG_MAX_ANGLE * bar_width) / bar_total;

  graphics_context_set_fill_color(ctx,
    light_theme ? GColorLightGray : GColorDarkGray);
  graphics_fill_radial(ctx, bounds, GOvalScaleModeFitCircle, RING_WIDTH,
                       0, TRIG_MAX_ANGLE);
  if(filled > 0) {
    graphics_context_set_fill_color(ctx, tea_progress_color());
    graphics_fill_radial(ctx, bounds, GOvalScaleModeFitCircle, RING_WIDTH,
                         0, filled);
  }

  for(int i = 1; i < mark_high; ++i) {
    int32_t angle = (TRIG_MAX_ANGLE * i) / mark_high;
    bool passed = angle < filled;
    /* Marks stay visible on the filled part, in the background color. */
    graphics_context_set_stroke_color(ctx,
      passed ? theme_background() : theme_foreground());
    if(i == mark_low) {
      graphics_context_set_stroke_width(ctx, 5);
      graphics_draw_line(ctx, ring_point(center, inner - 1, angle),
                         ring_point(center, outer + 1, angle));
    } else if(i % 4 == 0) {
      graphics_context_set_stroke_width(ctx, 3);
      graphics_draw_line(ctx, ring_point(center, inner, angle),
                         ring_point(center, outer, angle));
    } else {
      graphics_context_set_stroke_width(ctx, 2);
      graphics_draw_line(ctx, ring_point(center, inner + 4, angle),
                         ring_point(center, outer - 4, angle));
    }
  }
}
#endif

static void progress_paint_callback(Layer *layer, GContext *ctx)
{
  GRect bounds = layer_get_bounds(layer);

  int h = bounds.size.h - 2 * PROGRESS_MARGIN;
  int mark_low = entries[selected_entry].quarts_low;
  int mark_high = entries[selected_entry].quarts_high;

  /* Bordure pleine : epaisseur deterministe de 3 pixels. */
  graphics_context_set_fill_color(ctx, theme_foreground());
  graphics_fill_rect(ctx, bounds, 5, GCornersAll);
  graphics_context_set_fill_color(ctx, theme_background());
  graphics_fill_rect(ctx,
    GRect(PROGRESS_MARGIN, PROGRESS_MARGIN, bar_total, h),
    2, GCornersAll);

  graphics_context_set_fill_color(ctx, tea_progress_color());
  if(bar_width > 0) {
    graphics_fill_rect(ctx,
      GRect(PROGRESS_MARGIN, PROGRESS_MARGIN, bar_width, h),
      2, GCornersAll);
  }

  graphics_context_set_stroke_color(ctx, theme_foreground());
  graphics_context_set_stroke_width(ctx, 1);
  for(int i = 1; i < mark_high; ++i) {
    int x = PROGRESS_MARGIN + (bar_total * i) / mark_high;
    bool passed = x < PROGRESS_MARGIN + bar_width;
    if(i == mark_low) {
      /* The first alert: a thick mark, inverted once the bar passes it. */
      graphics_context_set_stroke_color(ctx,
        passed ? theme_background() : theme_foreground());
      graphics_context_set_stroke_width(ctx, 3);
      graphics_draw_line(ctx, GPoint(x, 4), GPoint(x, bounds.size.h - 5));
      graphics_context_set_stroke_color(ctx, theme_foreground());
      graphics_context_set_stroke_width(ctx, 1);
    } else if(!passed) {
      int inset = (i % 4) ? 10 : 7;
      graphics_draw_line(ctx,
        GPoint(x, inset),
        GPoint(x, bounds.size.h - inset - 1));
    }
  }
}

static void separator_paint_callback(Layer *layer, GContext *ctx)
{
  graphics_context_set_fill_color(ctx, theme_foreground());
  graphics_fill_rect(ctx, layer_get_bounds(layer), 0, GCornerNone);
}

/* A point of the cup drawing, at the current cup scale. */
static GPoint cup_point(GPoint p)
{
  if(cup_scale == 100) {
    return p;
  }
  return GPoint((p.x * cup_scale + (p.x < 0 ? -50 : 50)) / 100,
                (p.y * cup_scale + 50) / 100);
}

static void cup_draw_outline(GContext *ctx, int cx,
                             const GPoint *points, size_t count)
{
  for(size_t i = 1; i < count; ++i) {
    GPoint a = cup_point(points[i - 1]);
    GPoint b = cup_point(points[i]);
    graphics_draw_line(ctx, GPoint(cx + a.x, a.y), GPoint(cx + b.x, b.y));
  }
}

static void cup_fill_shape(GContext *ctx, int cx,
                           GPoint *points, uint32_t count)
{
  GPoint scaled[16];
  if(cup_scale != 100 && count <= ARRAY_LENGTH(scaled)) {
    for(uint32_t i = 0; i < count; ++i) {
      scaled[i] = cup_point(points[i]);
    }
    points = scaled;
  }
  GPathInfo info = {
    .num_points = count,
    .points = points
  };
  GPath *path = gpath_create(&info);
  if(!path) {
    return;
  }
  gpath_move_to(path, GPoint(cx, 0));
  gpath_draw_filled(ctx, path);
  gpath_destroy(path);
}

static void steam_stop(void)
{
  steam_running = false;
  if(steam_timer) {
    app_timer_cancel(steam_timer);
    steam_timer = NULL;
  }
}

static void steam_timer_callback(void *context)
{
  steam_timer = NULL;
  if(!steam_running || !cup_layer) {
    return;
  }

  steam_phase = (steam_phase + 1) % 24;
  layer_mark_dirty(cup_layer);
  steam_timer = app_timer_register(125, steam_timer_callback, NULL);
}

static void steam_start(void)
{
  steam_stop();
  steam_phase = 0;
  if(cup_layer) {
    layer_mark_dirty(cup_layer);
  }
  if(!steam_enabled) {
    return;
  }
  steam_running = true;
  steam_timer = app_timer_register(125, steam_timer_callback, NULL);
}

static void steam_draw(GContext *ctx, int cx,
                       const GPoint *points, size_t count,
                       uint8_t offset)
{
  if(count < 2) {
    return;
  }

  GPoint scaled[8];
  if(cup_scale != 100 && count <= ARRAY_LENGTH(scaled)) {
    for(size_t i = 0; i < count; ++i) {
      scaled[i] = cup_point(points[i]);
    }
    points = scaled;
  }

  static const int8_t wave[] = {
     0,  1,  1,  1,  2,  2,  2,  2,
     2,  1,  1,  1,  0, -1, -1, -1,
    -2, -2, -2, -2, -2, -1, -1, -1
  };

  int min_x = points[0].x;
  int max_x = points[0].x;
  int min_y = points[0].y;
  int max_y = points[0].y;

  for(size_t i = 1; i < count; ++i) {
    if(points[i].x < min_x) min_x = points[i].x;
    if(points[i].x > max_x) max_x = points[i].x;
    if(points[i].y < min_y) min_y = points[i].y;
    if(points[i].y > max_y) max_y = points[i].y;
  }

  int center_x = cx + (min_x + max_x) / 2;

  for(int y = min_y + 1; y <= max_y; ++y) {
    int phase0 = (y - 1 + steam_phase + offset) % 24;
    int phase1 = (y + steam_phase + offset) % 24;

    bool thin_tip = (y <= min_y + 3) || (y > max_y - 3);
    graphics_context_set_stroke_width(ctx, thin_tip ? 1 : 2);

    graphics_draw_line(ctx,
      GPoint(center_x + wave[phase0], y - 1),
      GPoint(center_x + wave[phase1], y));
  }

  graphics_context_set_stroke_width(ctx, 2);
}

static GColor cup_mix_color(GColor a, GColor b, int amount) {
  int r = (((a.argb >> 4) & 3) * (3 - amount)
         + ((b.argb >> 4) & 3) * amount + 1) / 3;
  int g = (((a.argb >> 2) & 3) * (3 - amount)
         + ((b.argb >> 2) & 3) * amount + 1) / 3;
  int bl = ((a.argb & 3) * (3 - amount)
          + (b.argb & 3) * amount + 1) / 3;
  return (GColor){.argb = (uint8_t)(0xC0 | (r << 4) | (g << 2) | bl)};
}

static void cup_paint_callback(Layer *layer, GContext *ctx) {
  int cx = layer_get_bounds(layer).size.w / 2;
  /* Smaller cup inside the ring; the arrows share the shape helper. */
  cup_scale = RING_MODE() ? 72 : 100;

  static const GPoint rim[] = {
    {-29,30}, {-26,28}, {-21,26}, {-11,25},
    {11,25}, {21,26}, {26,28}, {29,30},
    {26,33}, {21,35}, {11,36}, {-11,36},
    {-21,35}, {-26,33}, {-29,30}
  };
  static const GPoint body[] = {
    {-29,30}, {-28,37}, {-25,44}, {-22,49},
    {-18,54}, {-12,57}, {-6,58}, {6,58},
    {12,57}, {18,54}, {22,49}, {25,44},
    {28,37}, {29,30}
  };
  static const GPoint handle[] = {
    {28,31}, {32,31}, {36,32}, {39,34},
    {40,37}, {39,40}, {37,43}, {34,45},
    {30,47}, {25,48}
  };
  static const GPoint saucer[] = {
    {-22,53}, {-30,54}, {-36,56}, {-40,58},
    {-37,60}, {-31,61}, {-20,62}, {-9,63},
    {9,63}, {20,62}, {31,61}, {37,60},
    {40,58}, {36,56}, {30,54}, {22,53}
  };
  static GPoint saucer_band[] = {
    {-24,62}, {24,62}, {24,64}, {18,66},
    {-18,66}, {-24,64}
  };
  static GPoint liquid_body[] = {
    {-25,35}, {25,35}, {24,43}, {21,48},
    {17,52}, {11,55}, {6,56}, {-6,56},
    {-11,55}, {-17,52}, {-21,48}, {-24,43}
  };
  static GPoint liquid_surface[] = {
    {-25,35}, {-23,33}, {-18,32}, {-9,31},
    {9,31}, {18,32}, {23,33}, {25,35},
    {23,37}, {18,38}, {9,39}, {-9,39},
    {-18,38}, {-23,37}
  };
  static GPoint liquid_shadow[] = {
    {21,40}, {24,38}, {23,44}, {20,49},
    {15,52}, {9,55}, {-3,56}, {-11,54},
    {1,54}, {11,50}, {18,46}
  };
  static const GPoint glass_reflection[] = {
    {-21,36}, {-20,41}, {-17,46}, {-13,51},
    {-10,53}
  };
  static const GPoint surface_front[] = {
    {-25,35}, {-23,37}, {-18,38}, {-9,39},
    {9,39}, {18,38}, {23,37}, {25,35}
  };
  static const GPoint steam_middle[] = {
    {0,20}, {3,17}, {3,13}, {-1,9}, {-1,5}, {2,1}
  };
  static const GPoint steam_left[] = {
    {-15,20}, {-12,17}, {-12,14}, {-16,11}, {-16,7}, {-13,5}
  };

  static const GPoint steam_right[] = {
    {15,20}, {18,17}, {18,14}, {14,11}, {14,7}, {17,5}
  };

  /* Quatre états : transparent, léger, infusé, terminé. */
  int total_s = entries[selected_entry].quarts_high * 15 + duration_offset_s;
  int first_s = entries[selected_entry].quarts_low * 15;
  if(total_s <= 0) total_s = 15;

  int elapsed_s = (int)(time(NULL) - start_s);
  if(elapsed_s < 0) elapsed_s = 0;
  if(elapsed_s > total_s) elapsed_s = total_s;

  int stage = 0;
  if(elapsed_s >= total_s) {
    stage = 3;
  } else if(elapsed_s * 2 >= total_s) {
    stage = elapsed_s >= first_s ? 2 : 1;
  }

  GColor pale_yellow = (GColor){.argb = 0xFE}; /* RGB 255,255,170 */
  GColor yellow = (GColor){.argb = 0xFC};      /* RGB 255,255,0 */
  GColor amber = (GColor){.argb = 0xF8};       /* RGB 255,170,0 */
  GColor orange = (GColor){.argb = 0xF4};      /* RGB 255,85,0 */

  GColor liquid_fill = theme_background();
  uint8_t color_id = tea_colors[selected_entry];

  if(stage > 0) {
    if(color_id == 0) {
      /* Thé blanc. */
      liquid_fill = stage == 1 ? GColorWhite
                  : stage == 2 ? pale_yellow : yellow;
    } else if(color_id == 2 || color_id == 3) {
      /* Thé noir et oolong. */
      liquid_fill = stage == 1 ? yellow
                  : stage == 2 ? amber : orange;
    } else {
      /* Thé vert et tisane. */
      liquid_fill = stage == 1 ? pale_yellow
                  : stage == 2 ? yellow : amber;
    }
  }

  bool colored = liquid_fill.argb != theme_background().argb;
  GColor surface_color = colored
    ? cup_mix_color(liquid_fill, GColorWhite, 1)
    : theme_background();
  GColor shadow_color = colored
    ? cup_mix_color(liquid_fill, GColorBlack, 1)
    : theme_background();

  graphics_context_set_fill_color(ctx, theme_background());
  graphics_fill_rect(ctx, layer_get_bounds(layer), 0, GCornerNone);

  graphics_context_set_fill_color(ctx, theme_foreground());
  cup_fill_shape(ctx, cx, saucer_band,
    sizeof(saucer_band) / sizeof(saucer_band[0]));

  graphics_context_set_fill_color(ctx, liquid_fill);
  cup_fill_shape(ctx, cx, liquid_body,
    sizeof(liquid_body) / sizeof(liquid_body[0]));

  if(colored) {
    graphics_context_set_fill_color(ctx, shadow_color);
    cup_fill_shape(ctx, cx, liquid_shadow,
      sizeof(liquid_shadow) / sizeof(liquid_shadow[0]));
  }

  graphics_context_set_fill_color(ctx, surface_color);
  cup_fill_shape(ctx, cx, liquid_surface,
    sizeof(liquid_surface) / sizeof(liquid_surface[0]));

  if(colored) {
    graphics_context_set_stroke_color(ctx, shadow_color);
    graphics_context_set_stroke_width(ctx, 1);
    cup_draw_outline(ctx, cx, surface_front,
      sizeof(surface_front) / sizeof(surface_front[0]));
  }

  graphics_context_set_stroke_color(ctx, theme_foreground());
  for(size_t i = 1;
      i < sizeof(glass_reflection) / sizeof(glass_reflection[0]); ++i) {
    graphics_context_set_stroke_width(ctx, i <= 2 ? 2 : 1);
    GPoint a = cup_point(glass_reflection[i - 1]);
    GPoint b = cup_point(glass_reflection[i]);
    graphics_draw_line(ctx, GPoint(cx + a.x, a.y), GPoint(cx + b.x, b.y));
  }

  graphics_context_set_stroke_color(ctx, theme_foreground());
  graphics_context_set_stroke_width(ctx, 2);

  graphics_context_set_stroke_width(ctx, 2);
  cup_draw_outline(ctx, cx, saucer, sizeof(saucer) / sizeof(saucer[0]));

  /* Contours de la tasse et de son anse : 2 pixels. */
  graphics_context_set_stroke_width(ctx, 2);
  cup_draw_outline(ctx, cx, handle, sizeof(handle) / sizeof(handle[0]));
  cup_draw_outline(ctx, cx, body, sizeof(body) / sizeof(body[0]));
  cup_draw_outline(ctx, cx, rim, sizeof(rim) / sizeof(rim[0]));

  steam_draw(ctx, cx, steam_left, sizeof(steam_left) / sizeof(steam_left[0]), 0);
  steam_draw(ctx, cx, steam_middle, sizeof(steam_middle) / sizeof(steam_middle[0]), 4);
  steam_draw(ctx, cx, steam_right, sizeof(steam_right) / sizeof(steam_right[0]), 8);
  cup_scale = 100;
}

static void play_alert_sound(bool final_alert) {
#ifdef PBL_SPEAKER
  if(!sound_enabled || speaker_is_muted()) {
    return;
  }

  static const SpeakerNote notes[] = {
    {
      .midi_note = 81,
      .waveform = SpeakerWaveformSine,
      .duration_ms = 150,
      .velocity = 100
    },
    {
      .midi_note = 0,
      .waveform = SpeakerWaveformSine,
      .duration_ms = 150
    },
    {
      .midi_note = 81,
      .waveform = SpeakerWaveformSine,
      .duration_ms = 150,
      .velocity = 100
    }
  };

  if(!speaker_play_notes(notes, final_alert ? 3 : 1, 40)) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "Sound alert could not start");
  }
#else
  (void)final_alert;
#endif
}

/* To save battery, the screen is redrawn only when something visible
   changes: the clock each minute, the bar when it grows by a pixel, the
   time left each half minute (each second in the last one). A NULL tick_time
   (a button press, the window opening) redraws everything. */
static void tick_handler(struct tm *tick_time, TimeUnits units_changed)
{
  bool force = tick_time == NULL;
  time_t now = time(NULL);
  struct tm *local = localtime(&now);
  char text[16];
  strftime(text, sizeof(text),
           clock_is_24h_style() ? "%H:%M" : "%I:%M", local);
  if(force || strcmp(text, clock_buf) != 0) {
    strcpy(clock_buf, text);
    text_layer_set_text(clock_layer, clock_buf);
  }

  int base_high = entries[selected_entry].quarts_high * 15;
  int total_s = base_high + duration_offset_s;
  if(total_s <= 0) {
    total_s = 15;
  }
  int base_low = entries[selected_entry].quarts_low * 15;
  int low_s = base_high > 0 ? (base_low * total_s) / base_high : base_low;

  int elapsed_s = (int)(now - start_s);
  if(elapsed_s < 0) {
    elapsed_s = 0;
  }
  int over_s = elapsed_s - total_s;
  update_bottom_line(over_s);

  /* The steam keeps moving 30 s after the end, then stays still. */
  if(over_s >= 30 && steam_running) {
    steam_stop();
    layer_mark_dirty(cup_layer);
  }

  /* Nobody came back: close, as a relaunch would not reopen it either. */
  if(over_s >= STALE_SESSION_S) {
    window_stack_pop_all(false);
    return;
  }

  if(elapsed_s > total_s) {
    elapsed_s = total_s;
  }

  int new_width = (bar_total * elapsed_s) / total_s;
  bool bar_moved = new_width != bar_width;
  bar_width = new_width;

  /* Time left, above the bar on the right: by half minutes, then in
     seconds during the last minute. */
  int remaining_s = total_s - elapsed_s;
  if(RING_MODE() && over_s >= 0) {
    snprintf(text, sizeof(text), "%s", ready_get_text()->now);
  } else if(remaining_s > 60) {
    /* Rounded up to the half minute, written like the total duration. */
    int rounded_s = ((remaining_s + 29) / 30) * 30;
    if(rounded_s % 60 == 0) {
      snprintf(text, sizeof(text), "%d min", rounded_s / 60);
    } else {
      snprintf(text, sizeof(text), "%d:30", rounded_s / 60);
    }
  } else {
    snprintf(text, sizeof(text), "%d:%02d", remaining_s / 60, remaining_s % 60);
  }
  if(duration_layer && (force || strcmp(text, remaining_buf) != 0)) {
    strcpy(remaining_buf, text);
    text_layer_set_text(duration_layer, remaining_buf);
  }

  /* Une seule vibration de fin ; l'horloge continue ensuite. */
  if(elapsed_s >= total_s) {
    if(prev_s < total_s) {
      layer_mark_dirty(cup_layer);
      if(confirm_cup_layer) {
        layer_mark_dirty(confirm_cup_layer);
      }
      static const uint32_t segments[] = {200, 150, 200};
      VibePattern pattern = {
        .durations = segments,
        .num_segments = 3
      };
      vibes_enqueue_custom_pattern(pattern);
      play_alert_sound(true);
    }
  } else if(prev_s >= 0 && prev_s < low_s && elapsed_s >= low_s) {
    vibes_short_pulse();
    play_alert_sound(false);
  }

  prev_s = elapsed_s;
  if(force || bar_moved) {
    layer_mark_dirty(progress_layer);
  }
}

static void window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);

  menu_layer = menu_layer_create(bounds);
  menu_layer_set_normal_colors(menu_layer,
    theme_background(), theme_foreground());
  menu_layer_set_highlight_colors(menu_layer,
    theme_foreground(), theme_background());

  menu_layer_set_callbacks(menu_layer, 0, (MenuLayerCallbacks){
      .get_num_rows = menu_get_num_rows_callback,
        .get_cell_height = menu_get_cell_height_callback,
        .draw_row = menu_draw_row_callback,
        .select_click = menu_select_callback
    });

  menu_layer_set_click_config_onto_window(menu_layer, window);
  layer_add_child(window_layer, menu_layer_get_layer(menu_layer));
}

static void window_unload(Window *window) {
  menu_layer_destroy(menu_layer);
}

static void confirm_continue(void)
{
  confirm_exit_app = false;
  /* confirm_open is reset when the brewing screen reappears. */
  window_stack_pop(true);
}

static void confirm_stop(void)
{
  /* Retire le minuteur masque sans le faire reapparaitre. */
  window_stack_remove(timer_window, false);

  clear_session();
  confirm_open = false;

  bool exit_app = confirm_exit_app;
  confirm_exit_app = false;

  if(exit_app) {
    /* Infusion terminee : quitter vers le cadran. */
    exit_reason_set(APP_EXIT_ACTION_PERFORMED_SUCCESSFULLY);
    window_stack_pop_all(false);
    return;
  }

  /* Ouverture par Retour : comportement habituel. */
  window_stack_pop(true);
}

static void confirm_back_handler(ClickRecognizerRef recognizer, void *context)
{
  confirm_stop();
}

static void confirm_brew_again(void)
{
  /* Same tea, its usual duration, from now. */
  start_s = time(NULL);
  duration_offset_s = 0;
  prev_s = -1;
  save_session();
  confirm_continue();
}

static void confirm_down_handler(ClickRecognizerRef recognizer, void *context)
{
  if(confirm_exit_app) {
    confirm_brew_again();
  } else {
    confirm_continue();
  }
}

static void confirm_click_provider(void *context)
{
  /* Select et Haut sont volontairement inactifs. */
  window_single_click_subscribe(BUTTON_ID_BACK, confirm_back_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, confirm_down_handler);
}

static void confirm_bar_paint_callback(Layer *layer, GContext *ctx)
{
  GRect bounds = layer_get_bounds(layer);
  const int band_w = 26;
#ifdef PBL_ROUND
  const int left_cx = band_w - 6;
  const int right_cx = bounds.size.w - band_w + 5;
#else
  const int left_cx = band_w / 2;
  const int right_cx = bounds.size.w - band_w / 2;
#endif

  graphics_context_set_fill_color(ctx, theme_foreground());
  graphics_fill_rect(ctx, GRect(0, 0, band_w, bounds.size.h), 0, GCornerNone);
  graphics_fill_rect(ctx,
    GRect(bounds.size.w - band_w, 0, band_w, bounds.size.h),
    0, GCornerNone);

  graphics_context_set_fill_color(ctx, theme_background());

  /* Fleche gauche, en face du bouton Retour : Stop. */
#ifdef PBL_ROUND
  const int stop_y = bounds.size.h / 3 - 12;
  const int continue_y = bounds.size.h * 2 / 3 + 12;
#else
  const int stop_y = bounds.size.h / 4 - 18;
  const int continue_y = bounds.size.h * 3 / 4 + 18;
#endif

#ifdef PBL_ROUND
  GPoint left_arrow[] = {
    {6, stop_y - 6},
    {6, stop_y + 6},
    {-6, stop_y}
  };
#else
  GPoint left_arrow[] = {
    {8, stop_y - 10},
    {8, stop_y + 10},
    {-10, stop_y}
  };
#endif
  cup_fill_shape(ctx, left_cx, left_arrow, 3);

  /* Fleche droite, en face du bouton Bas : Continue. */
#ifdef PBL_ROUND
  static GPoint right_arrow[] = {
    {-6, -16}, {-6, -4}, {6, -10}
  };
#else
  static GPoint right_arrow[] = {
    {-8, -20}, {-8, 0}, {10, -10}
  };
#endif
  GPoint right_shape[3];
  for(int i = 0; i < 3; ++i) {
    right_shape[i] = GPoint(right_arrow[i].x,
                            continue_y + 10 + right_arrow[i].y);
  }
  cup_fill_shape(ctx, right_cx, right_shape, 3);
}

static void confirm_cup_paint_callback(Layer *layer, GContext *ctx)
{
  cup_paint_callback(layer, ctx);

  int cx = layer_get_bounds(layer).size.w / 2;
  GPoint bottom_left = GPoint(cx - 38, 68);
  GPoint top_right = GPoint(cx + 34, 6);

  /* Un halo detache la barre du dessin de la tasse. */
  graphics_context_set_stroke_color(ctx, theme_background());
  graphics_context_set_stroke_width(ctx, 8);
  graphics_draw_line(ctx, bottom_left, top_right);

  graphics_context_set_stroke_color(ctx, theme_foreground());
  graphics_context_set_stroke_width(ctx, 5);
  graphics_draw_line(ctx, bottom_left, top_right);
  graphics_context_set_stroke_width(ctx, 1);
}

/* Texts of the stop screen, in the language of the watch.
   Keep them short: about 13 characters fit on one line. */
typedef struct confirm_text {
  char lang[3];
  const char *stop;
  const char *to_menu;
  const char *resume;
  const char *finish;
  const char *to_watchface;
  const char *again;
} confirm_text;

static const confirm_text *confirm_get_text(void)
{
  static const confirm_text texts[] = {
    {"en", "Stop brewing?", "to the menu", "Continue?",
     "Finish?", "to watchface", "Brew\nagain?"},
    {"fr", "Arrêter ?", "vers le menu", "Continuer ?",
     "Terminer ?", "vers le cadran", "Relancer\nl'infusion ?"},
    {"de", "Beenden?", "zum Menü", "Weiter?",
     "Fertig?", "zur Uhr", "Neu\naufgießen?"},
    {"es", "¿Detener?", "al menú", "¿Continuar?",
     "¿Terminar?", "a la esfera", "¿Otra\ninfusión?"},
    {"it", "Fermare?", "al menu", "Continuare?",
     "Finire?", "al quadrante", "Altra\ninfusione?"},
    {"pt", "Parar?", "para o menu", "Continuar?",
     "Terminar?", "ao mostrador", "Nova\ninfusão?"}
  };

  const char *locale = i18n_get_system_locale();
  if(locale) {
    for(size_t i = 0; i < ARRAY_LENGTH(texts); ++i) {
      if(strncmp(locale, texts[i].lang, 2) == 0) {
        return &texts[i];
      }
    }
  }
  /* Any other language: English. */
  return &texts[0];
}

/* Distance from a two-line text's top to the gap between its lines. */
#define CONFIRM_TWO_LINES_UP 35

static TextLayer *confirm_text_create(Layer *root, GRect frame,
                                      GTextAlignment alignment,
                                      const char *content)
{
  TextLayer *layer = text_layer_create(frame);
  text_layer_set_font(layer, fonts_get_system_font(FONT_KEY_GOTHIC_28));
  text_layer_set_text_alignment(layer, alignment);
  text_layer_set_background_color(layer, GColorClear);
  text_layer_set_text_color(layer, theme_foreground());
  text_layer_set_text(layer, content);
  layer_add_child(root, text_layer_get_layer(layer));
  return layer;
}

static void confirm_window_load(Window *window)
{
  const confirm_text *text = confirm_get_text();
  window_set_background_color(window, theme_background());
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);
  const int band_w = 26;
  const int text_margin = 6;
  const int center_w = bounds.size.w - 2 * band_w - 2 * text_margin;
#ifdef PBL_ROUND
  const int stop_y = bounds.size.h / 3 - 12;
  const int continue_y = bounds.size.h * 2 / 3 + 12;
#else
  const int stop_y = bounds.size.h / 4 - 18;
  const int continue_y = bounds.size.h * 3 / 4 + 18;
#endif

  /* Same font everywhere. A two-line text puts the gap between its
     lines in front of its arrow, a one-line text its middle. */
  /* The leading spaces are not shown, but without them the watch drops
     a T at the start of a left-aligned line ("Terminer", "to the menu"). */
  static char stop_buf[48];
  snprintf(stop_buf, sizeof(stop_buf), " %s\n %s",
           confirm_exit_app ? text->finish : text->stop,
           confirm_exit_app ? text->to_watchface : text->to_menu);
  confirm_stop_layer = confirm_text_create(root,
    GRect(band_w + text_margin, stop_y - CONFIRM_TWO_LINES_UP, center_w,
          2 * CONFIRM_TWO_LINES_UP + 4),
    GTextAlignmentLeft, stop_buf);

  if(confirm_exit_app) {
    confirm_continue_layer = confirm_text_create(root,
      GRect(band_w + text_margin, continue_y - CONFIRM_TWO_LINES_UP,
            center_w, 2 * CONFIRM_TWO_LINES_UP + 4),
      GTextAlignmentRight, text->again);
  } else {
    confirm_continue_layer = confirm_text_create(root,
      GRect(band_w + text_margin, continue_y - 20, center_w, 40),
      GTextAlignmentRight, text->resume);
  }

  confirm_bar_layer = layer_create(bounds);
  layer_set_update_proc(confirm_bar_layer, confirm_bar_paint_callback);
  layer_add_child(root, confirm_bar_layer);

#ifndef PBL_ROUND
  /* Meme tasse que sur l'ecran d'infusion, centree entre les textes.
     The round screen has no room for it between the two-line texts. */
  confirm_cup_layer = layer_create(
    GRect((bounds.size.w - 100) / 2, bounds.size.h / 2 - 34, 100, 74));
  layer_set_update_proc(confirm_cup_layer, confirm_cup_paint_callback);
  layer_add_child(root, confirm_cup_layer);
#endif
}

static void confirm_window_unload(Window *window)
{
  if(confirm_cup_layer) {
    layer_destroy(confirm_cup_layer);
  }
  confirm_cup_layer = NULL;
  layer_destroy(confirm_bar_layer);
  text_layer_destroy(confirm_stop_layer);
  text_layer_destroy(confirm_continue_layer);
  confirm_bar_layer = NULL;
  confirm_stop_layer = NULL;
  confirm_continue_layer = NULL;
}

static void update_duration_label(void)
{
  int total_s = entries[selected_entry].quarts_high * 15 + duration_offset_s;
  if(total_s <= 0) total_s = 15;
  if(total_s % 60 == 0) {
    snprintf(duration_buf, sizeof(duration_buf), "%d min", total_s / 60);
  } else {
    snprintf(duration_buf, sizeof(duration_buf),
             "%d:%02d", total_s / 60, total_s % 60);
  }
  /* Shown under the bar, after the temperature. */
  update_temperature_text();
}

static void toast_timer_callback(void *context)
{
  toast_timer = NULL;
  toast_visible = false;
  toast_delta_s = 0;
  if(toast_layer) {
    layer_mark_dirty(toast_layer);
  }
  vibes_short_pulse();
}

static void show_toast_delta(int delta)
{
  if(!toast_visible) {
    toast_delta_s = delta;
  } else {
    toast_delta_s += delta;
  }
  toast_visible = true;

  int abs_s = toast_delta_s >= 0 ? toast_delta_s : -toast_delta_s;
  char sign = toast_delta_s >= 0 ? '+' : '-';

  if(abs_s % 60 == 0) {
    snprintf(toast_buf, sizeof(toast_buf), "%c%d min", sign, abs_s / 60);
  } else if(abs_s >= 60) {
    snprintf(toast_buf, sizeof(toast_buf), "%c%d:%02d", sign, abs_s / 60, abs_s % 60);
  } else {
    snprintf(toast_buf, sizeof(toast_buf), "%c%ds", sign, abs_s);
  }

  if(toast_timer) {
    app_timer_cancel(toast_timer);
  }
  toast_timer = app_timer_register(1200, toast_timer_callback, NULL);

  if(toast_layer) {
    layer_mark_dirty(toast_layer);
  }
}

static void toast_paint_callback(Layer *layer, GContext *ctx)
{
  if(!toast_visible) {
    return;
  }
  GRect bounds = layer_get_bounds(layer);

  /* Badge au centre de la jauge */
  int badge_w = 84;
  int badge_h = bounds.size.h;
  GRect badge_rect = GRect((bounds.size.w - badge_w) / 2, 0, badge_w, badge_h);

  graphics_context_set_fill_color(ctx, theme_background());
  graphics_fill_rect(ctx, badge_rect, 4, GCornersAll);

  graphics_context_set_stroke_color(ctx, theme_foreground());
  graphics_context_set_stroke_width(ctx, 1);
  graphics_draw_round_rect(ctx, badge_rect, 4);

  graphics_context_set_text_color(ctx, theme_foreground());
  graphics_draw_text(ctx, toast_buf,
                     fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD),
                     GRect(badge_rect.origin.x, badge_rect.origin.y - 2, badge_w, badge_h),
                     GTextOverflowModeFill, GTextAlignmentCenter, NULL);
}

static void timer_up_handler(ClickRecognizerRef recognizer, void *context)
{
  int base_total = entries[selected_entry].quarts_high * 15;
  int old_total = base_total + duration_offset_s;

  time_t now = time(NULL);
  int elapsed_s = (int)(now - start_s);
  if(elapsed_s < 0) elapsed_s = 0;

  if(elapsed_s >= old_total) {
    /* Tea already ready: 30 s more from now, not from the old end. */
    duration_offset_s = elapsed_s + 30 - base_total;
    /* No alert for a point already passed. */
    prev_s = elapsed_s;
  } else {
    duration_offset_s += 30;
  }
  save_session();

  /* Si le timer etait termine, relancer la vapeur */
  if(elapsed_s >= old_total) {
    steam_start();
  }

  show_toast_delta(30);
  update_duration_label();
  tick_handler(NULL, SECOND_UNIT);
}

static void timer_down_handler(ClickRecognizerRef recognizer, void *context)
{
  int base_total = entries[selected_entry].quarts_high * 15;
  int current_total = base_total + duration_offset_s;
  time_t now = time(NULL);
  int elapsed_s = (int)(now - start_s);
  if(elapsed_s < 0) elapsed_s = 0;

  /* On ne peut pas descendre en dessous de 30s ni en dessous du temps deja ecoule */
  int min_allowed = elapsed_s > 30 ? elapsed_s : 30;
  if(current_total <= min_allowed) {
    return;
  }

  int target = current_total - 30;
  if(target < min_allowed) {
    target = min_allowed;
  }

  int actual_delta = current_total - target;
  duration_offset_s -= actual_delta;
  prev_s = elapsed_s; /* empeche tout declenchement retroactif d'une alerte depassee */
  save_session();

  show_toast_delta(-actual_delta);
  update_duration_label();
  tick_handler(NULL, SECOND_UNIT);
}

static void timer_back_handler(ClickRecognizerRef recognizer, void *context)
{
  confirm_exit_app = false;
  confirm_open = true;
  window_stack_push(confirm_window, true);
}

static void timer_select_handler(ClickRecognizerRef recognizer, void *context)
{
  int total_s = entries[selected_entry].quarts_high * 15 + duration_offset_s;
  if(total_s <= 0) {
    total_s = 15;
  }

  /* Inactif tant que la duree ajustee n'est pas ecoulee. */
  if((int)(time(NULL) - start_s) < total_s) {
    return;
  }

  confirm_exit_app = true;
  confirm_open = true;
  window_stack_push(confirm_window, true);
}

static void timer_click_provider(void *context)
{
  window_single_click_subscribe(BUTTON_ID_BACK, timer_back_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, timer_select_handler);
  window_single_click_subscribe(BUTTON_ID_UP, timer_up_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, timer_down_handler);
}

#ifdef PBL_ROUND
static TextLayer *ring_text_create(Layer *root, GRect frame, const char *font)
{
  TextLayer *layer = text_layer_create(frame);
  text_layer_set_font(layer, fonts_get_system_font(font));
  text_layer_set_text_alignment(layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(layer, GTextOverflowModeTrailingEllipsis);
  text_layer_set_background_color(layer, GColorClear);
  text_layer_set_text_color(layer, theme_foreground());
  layer_add_child(root, text_layer_get_layer(layer));
  return layer;
}

/* Round screen, ring timer: the gauge goes around the screen; inside it,
   from the top: the clock in the tea's color, the tea, a smaller cup, the
   time left and the temperature. */
static void timer_ring_layout(Layer *root, GRect bounds)
{
  int w = bounds.size.w;

  bar_total = RING_STEPS;
  progress_layer = layer_create(bounds);
  layer_set_update_proc(progress_layer, ring_paint_callback);
  layer_add_child(root, progress_layer);

  clock_layer = ring_text_create(root, GRect(0, 22, w, 56),
                                 FONT_KEY_ROBOTO_BOLD_SUBSET_49);
  text_layer_set_text_color(clock_layer, ring_clock_color());

  name_layer = ring_text_create(root, GRect(30, 76, w - 60, 30),
                                FONT_KEY_GOTHIC_24_BOLD);

  /* Narrow: the cup layer paints its background, which would cut the ring. */
  cup_layer = layer_create(GRect(w / 2 - 45, 110, 90, 50));
  layer_set_update_proc(cup_layer, cup_paint_callback);
  layer_add_child(root, cup_layer);

  duration_layer = ring_text_create(root, GRect(30, 150, w - 60, 48),
                                    FONT_KEY_BITHAM_42_BOLD);

  temperature_layer = ring_text_create(root, GRect(40, 197, w - 80, 30),
                                       FONT_KEY_GOTHIC_24_BOLD);

  toast_layer = layer_create(GRect(0, 162, w, 28));
  layer_set_update_proc(toast_layer, toast_paint_callback);
  layer_add_child(root, toast_layer);
}
#endif

static void timer_window_load(Window *window) {
  window_set_background_color(window, theme_background());
  window_set_click_config_provider(window, timer_click_provider);
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);
  int w = bounds.size.w;
  int h = bounds.size.h;

#ifdef PBL_ROUND
  ring_active = ring_setting;
  if(RING_MODE()) {
    timer_ring_layout(root, bounds);
    return;
  }
#endif

  /* Bandeau de 56 px : moins du quart de l'écran Emery. */
#ifdef PBL_ROUND
  clock_top_layer = layer_create(GRect(0, 0, w, 4));
  layer_set_update_proc(clock_top_layer, clock_top_paint_callback);
  layer_add_child(root, clock_top_layer);

  clock_layer = text_layer_create(GRect(0, 4, w, 52));
#else
  clock_layer = text_layer_create(GRect(0, 0, w, 56));
#endif
  text_layer_set_font(clock_layer,
                     fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_alignment(clock_layer, GTextAlignmentCenter);
  text_layer_set_background_color(clock_layer, tea_accent());
  text_layer_set_text_color(clock_layer, tea_clock_foreground());
  layer_add_child(root, text_layer_get_layer(clock_layer));

  separator_layer = layer_create(GRect(0, 56, w, 2));
  layer_set_update_proc(separator_layer, separator_paint_callback);
  layer_add_child(root, separator_layer);

  name_layer = text_layer_create(
    GRect(4, PBL_IF_ROUND_ELSE(59, 55), w - 8, 37));
  text_layer_set_font(name_layer,
                     fonts_get_system_font(FONT_KEY_GOTHIC_28_BOLD));
  text_layer_set_text_alignment(name_layer, GTextAlignmentCenter);
  text_layer_set_overflow_mode(name_layer, GTextOverflowModeTrailingEllipsis);
  text_layer_set_background_color(name_layer, GColorClear);
  text_layer_set_text_color(name_layer, theme_foreground());
  layer_add_child(root, text_layer_get_layer(name_layer));

  /* On Emery the cup sits a little higher so that long durations
     ("16 min") clear the saucer. */
#ifdef PBL_ROUND
  const int cup_y = 94;
#else
  const int cup_y = 88;
#endif
  cup_layer = layer_create(GRect(0, cup_y, w, 68));
  layer_set_update_proc(cup_layer, cup_paint_callback);
  layer_add_child(root, cup_layer);

  /* The times sit above the bar, beside the cup; the recommended
     temperature sits below it, centered. */
#ifdef PBL_ROUND
  const int progress_margin = 40;
  const int progress_y = h - 78;
  const int label_margin = 40;
  const int temperature_margin = 50;
#else
  const int progress_margin = 12;
  const int progress_y = h - 56;
  const int label_margin = 12;
  const int temperature_margin = 4;
#endif
  const int label_y = progress_y - PBL_IF_ROUND_ELSE(29, 28);
  const int temperature_y = progress_y + 27;

  bar_total = w - 2 * progress_margin - 2 * PROGRESS_MARGIN;
  progress_layer = layer_create(
    GRect(progress_margin, progress_y, w - 2 * progress_margin, 28));
  layer_set_update_proc(progress_layer, progress_paint_callback);
  layer_add_child(root, progress_layer);

  toast_layer = layer_create(
    GRect(progress_margin, progress_y, w - 2 * progress_margin, 28));
  layer_set_update_proc(toast_layer, toast_paint_callback);
  layer_add_child(root, toast_layer);

  duration_layer = text_layer_create(
    GRect(w / 2, label_y, w / 2 - label_margin, 32));
  text_layer_set_font(duration_layer,
                     fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(duration_layer, GTextAlignmentRight);
  text_layer_set_background_color(duration_layer, GColorClear);
  text_layer_set_text_color(duration_layer, theme_foreground());
  layer_add_child(root, text_layer_get_layer(duration_layer));


  temperature_layer = text_layer_create(GRect(temperature_margin, temperature_y,
    w - 2 * temperature_margin, 32));
  text_layer_set_font(temperature_layer,
                     fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  text_layer_set_text_alignment(temperature_layer, GTextAlignmentCenter);
  text_layer_set_background_color(temperature_layer, GColorClear);
  text_layer_set_text_color(temperature_layer, theme_foreground());
  layer_add_child(root, text_layer_get_layer(temperature_layer));
}

static void timer_window_appear(Window *window) {
  tea_entry *entry = entries + selected_entry;
  text_layer_set_text(name_layer, entry->name);
  update_tea_colors();
  update_temperature_text();

  bool back_from_confirm = confirm_open;
  confirm_open = false;

  if(!load_session()) {
    start_s = time(NULL);
    duration_offset_s = 0;
    save_session();
    prev_s = -1;
  } else {
    int restored_total_s = entry->quarts_high * 15 + duration_offset_s;
    int restored_elapsed_s = (int)(time(NULL) - start_s);

    if(restored_total_s <= 0) {
      restored_total_s = 15;
    }
    if(restored_elapsed_s < 0) {
      restored_elapsed_s = 0;
    }
    if(restored_elapsed_s > restored_total_s) {
      restored_elapsed_s = restored_total_s;
    }

    /* Ne rejoue pas une alerte deja passee pendant l'interruption.
       The stop screen is not an interruption: the brew was followed all
       along, so prev_s is right and no alert can slip through. */
    if(!back_from_confirm) {
      prev_s = restored_elapsed_s;
    }

    /* Relaunched by the end-of-brew wakeup: play the final alert now. */
    if(launched_by_wakeup) {
      launched_by_wakeup = false;
      prev_s = -1;
    }
  }

  update_duration_label();
  bar_width = 0;

  /* Steam first: the tick stops it if the tea has been ready a while. */
  steam_start();
  tick_handler(NULL, SECOND_UNIT);
  tick_timer_service_subscribe(SECOND_UNIT, tick_handler);
}

static void timer_window_disappear(Window *window) {
  steam_stop();
  if(toast_timer) {
    app_timer_cancel(toast_timer);
    toast_timer = NULL;
  }
  toast_visible = false;

  /* Keep following the brew under the stop screen, so alerts still fire.
     If the brew is stopped, timer_window_unload ends the ticks. */
  if(!confirm_open) {
    tick_timer_service_unsubscribe();
  }

  /* Une disparition de fenetre ne signifie pas un arret volontaire. */
}

static void timer_window_unload(Window *window) {
  steam_stop();
  tick_timer_service_unsubscribe();
  text_layer_destroy(name_layer);
  text_layer_destroy(clock_layer);
#ifdef PBL_ROUND
  if(clock_top_layer) {
    layer_destroy(clock_top_layer);
  }
  clock_top_layer = NULL;
#endif
  text_layer_destroy(duration_layer);
  text_layer_destroy(temperature_layer);
  if(toast_timer) {
    app_timer_cancel(toast_timer);
    toast_timer = NULL;
  }
  layer_destroy(toast_layer);
  toast_layer = NULL;
  layer_destroy(progress_layer);
  layer_destroy(cup_layer);
  if(separator_layer) {
    layer_destroy(separator_layer);
  }
  separator_layer = NULL;
  clock_layer = NULL;
  name_layer = NULL;
  duration_layer = NULL;
  temperature_layer = NULL;
  showing_ready = false;
  cup_layer = NULL;
  progress_layer = NULL;
}

static void apply_theme(void)
{
  if(menu_layer) {
    menu_layer_set_normal_colors(menu_layer,
      theme_background(), theme_foreground());
    menu_layer_set_highlight_colors(menu_layer,
      theme_foreground(), theme_background());
    layer_mark_dirty(menu_layer_get_layer(menu_layer));
  }

  if(timer_window && clock_layer) {
    window_set_background_color(timer_window, theme_background());
    text_layer_set_text_color(name_layer, theme_foreground());
    text_layer_set_text_color(duration_layer, theme_foreground());
    text_layer_set_text_color(temperature_layer, theme_foreground());
    if(separator_layer) {
      layer_mark_dirty(separator_layer);
    }
    update_tea_colors();
    layer_mark_dirty(cup_layer);
    layer_mark_dirty(progress_layer);
  }
}

static void message_received(DictionaryIterator *iter, void *context)
{
  Tuple *tp = dict_find(iter, 0);
  if(!tp || tp->type != TUPLE_CSTRING) {
    APP_LOG(APP_LOG_LEVEL_DEBUG, "Invalid message");
    return;
  }
  if(strcmp(tp->value->cstring, "s") == 0) {
    Tuple *steam = dict_find(iter, 10);
    if(steam) {
      steam_enabled = steam->value->int32 != 0;
      persist_write_int(STORE_STEAM, steam_enabled ? 1 : 0);
      if(!steam_enabled) {
        steam_stop();
        steam_phase = 0;
        if(cup_layer) {
          layer_mark_dirty(cup_layer);
        }
      } else if(timer_window
          && window_stack_get_top_window() == timer_window) {
        steam_start();
      }
    }

    Tuple *sound = dict_find(iter, 9);
    if(sound) {
      sound_enabled = sound->value->int32 != 0;
      persist_write_int(STORE_SOUND, sound_enabled ? 1 : 0);
#ifdef PBL_SPEAKER
      if(!sound_enabled) {
        speaker_stop();
      }
#endif
    }
    return;
  }

  if(strcmp(tp->value->cstring, "t") == 0) {
    Tuple *theme = dict_find(iter, 8);
    if(theme) {
      light_theme = theme->value->int32 != 0;
      persist_write_int(STORE_THEME, light_theme ? 1 : 0);
      apply_theme();
    }
    Tuple *ring = dict_find(iter, 14);
    if(ring) {
      /* Applied the next time the timer opens. */
      ring_setting = ring->value->int32 != 0;
      persist_write_int(STORE_RING, ring_setting ? 1 : 0);
    }
    Tuple *unit = dict_find(iter, 13);
    if(unit) {
      fahrenheit = unit->value->int32 != 0;
      persist_write_int(STORE_FAHRENHEIT, fahrenheit ? 1 : 0);
      update_temperature_text();
      if(menu_layer) {
        layer_mark_dirty(menu_layer_get_layer(menu_layer));
      }
    }
    return;
  }

  if(tp->value->cstring[0] == 'u') {
    /* Single config entry */
    int idx;
    int count;

    tp = dict_find(iter, 1);
    if(!tp) { return; }
    idx = tp->value->int32;

    if(idx < 0 || idx >= MAX_ENTRIES) {
      return;
    }

    tp = dict_find(iter, 2);
    if(!tp) { return; }
    count = tp->value->int32;
    if(count < 1 || count > MAX_ENTRIES || idx >= count) {
      return;
    }

    tp = dict_find(iter, 3);
    if(!tp) { return; }
    strncpy(entries[idx].name, tp->value->cstring, sizeof(entries[0].name));
    entries[idx].name[sizeof(entries[idx].name) - 1] = '\0';

    tp = dict_find(iter, 4);
    if(!tp) { return; }
    strncpy(entries[idx].content, tp->value->cstring, sizeof(entries[0].content));
    entries[idx].content[sizeof(entries[idx].content) - 1] = '\0';

    tp = dict_find(iter, 5);
    if(!tp) { return; }
    int lo = tp->value->int32;
    
    tp = dict_find(iter, 6);
    if(!tp) { return; }
    int hi = tp->value->int32;
    if(lo > hi) {
      hi = lo;
    }
    entries[idx].quarts_low = lo;
    entries[idx].quarts_high = hi;

    Tuple *color = dict_find(iter, 7);
    int color_id = color ? color->value->int32 : 1;
    if(color_id < 0 || color_id > 4) {
      color_id = 1;
    }
    tea_colors[idx] = color_id;
    persist_write_int(STORE_COLOR_BASE + idx, color_id);

    Tuple *temp_low = dict_find(iter, 11);
    Tuple *temp_high = dict_find(iter, 12);
    int low = temp_low ? temp_low->value->int32 : 0;
    int high = temp_high ? temp_high->value->int32 : 0;
    if(low < 1 || low > 100) {
      low = 0;
      high = 0;
    }
    if(high < low || high > 100) {
      high = 0;
    }
    tea_temp_low[idx] = low;
    tea_temp_high[idx] = high;
    persist_write_int(STORE_TEMP_BASE + idx, low | (high << 8));

    if(idx == selected_entry) {
      update_tea_colors();
      update_temperature_text();
    }

    if(idx >= num_entries || idx+1 == count) {
      num_entries = idx + 1;
    }

    /* Le téléphone envoie les thés dans l'ordre, un par message. */
    if(idx + 1 == count) {
      bool saved = true;
      for(int i = 0; i < count; ++i) {
        int written = persist_write_data(
          STORE_ENTRY + i, &entries[i], sizeof(tea_entry));
        if(written != (int)sizeof(tea_entry)) {
          saved = false;
          APP_LOG(APP_LOG_LEVEL_ERROR,
            "Tea storage failed: %d (%d)", i, written);
        }
      }

      if(saved) {
        int written = persist_write_int(STORE_SIZE, count);
        if(written != (int)sizeof(int32_t)) {
          APP_LOG(APP_LOG_LEVEL_ERROR,
            "Tea count storage failed: %d", written);
        }
      }
    }

    menu_layer_reload_data(menu_layer);
    if(saved_current >=0 && saved_current < num_entries) {
      menu_layer_set_selected_index(menu_layer, (MenuIndex){.row=saved_current, .section=0}, MenuRowAlignCenter, false);
    }
    layer_mark_dirty(menu_layer_get_layer(menu_layer));
  }
}

static void message_dropped(AppMessageResult reason, void *context)
{
  /*  APP_LOG(APP_LOG_LEVEL_DEBUG, "Message dropped %d", reason); */
}

static void init(void) {
  /* Why was the app started: by the user, or by our wakeup? */
  launched_by_wakeup = launch_reason() == APP_LAUNCH_WAKEUP;

  steam_enabled = !persist_exists(STORE_STEAM)
    || persist_read_int(STORE_STEAM) != 0;
  sound_enabled = persist_exists(STORE_SOUND)
    && persist_read_int(STORE_SOUND) != 0;
  light_theme = persist_exists(STORE_THEME)
    && persist_read_int(STORE_THEME) != 0;
  fahrenheit = persist_exists(STORE_FAHRENHEIT)
    && persist_read_int(STORE_FAHRENHEIT) != 0;
  ring_setting = !persist_exists(STORE_RING)
    || persist_read_int(STORE_RING) != 0;
  num_entries = 0;
  for(int i=0; i<MAX_ENTRIES; ++i) {
    strcpy(entries[i].name, "Default tea");
    strcpy(entries[i].content, "Make in the usual way");
    entries[i].quarts_low = 12;
    entries[i].quarts_high = 20;
    int stored_color = persist_exists(STORE_COLOR_BASE + i)
      ? persist_read_int(STORE_COLOR_BASE + i) : 1;
    tea_colors[i] = (stored_color >= 0 && stored_color <= 4)
      ? stored_color : 1;
    int stored_temp = persist_exists(STORE_TEMP_BASE + i)
      ? persist_read_int(STORE_TEMP_BASE + i) : 0;
    tea_temp_low[i] = stored_temp & 0xff;
    tea_temp_high[i] = (stored_temp >> 8) & 0xff;
  }

  app_message_register_inbox_received(message_received);
  app_message_register_inbox_dropped(message_dropped);
  app_message_open(app_message_inbox_size_maximum(), 100);

  int ret;
  if(!persist_exists(STORE_VERSION) ||
     STORAGE_VERSION != persist_read_int(STORE_VERSION)) {
    // FIXME - pull from app, instead
    APP_LOG(APP_LOG_LEVEL_DEBUG, "Setting app config");
    ret = persist_write_int(STORE_VERSION, STORAGE_VERSION);
    APP_LOG(APP_LOG_LEVEL_DEBUG, "STORE_VERSION: %d", ret);
    ret = persist_write_int(STORE_SIZE, 0);
    DictionaryIterator *iter;
    app_message_outbox_begin(&iter);
    dict_write_cstring(iter, 0, "c");
    app_message_outbox_send();
  }
  num_entries = persist_read_int(STORE_SIZE);
  if(num_entries < 0 || num_entries > MAX_ENTRIES) {
    num_entries = 0;
  }

  for(int i = 0; i < num_entries; ++i) {
    int bytes = persist_read_data(
      STORE_ENTRY + i, &entries[i], sizeof(tea_entry));
    if(bytes != (int)sizeof(tea_entry)) {
      num_entries = 0;
      break;
    }
    entries[i].name[sizeof(entries[i].name) - 1] = '\0';
    entries[i].content[sizeof(entries[i].content) - 1] = '\0';
  }
  if(num_entries == 0) {
    num_entries = 1;
  }

  saved_current = -1;
  if(persist_exists(STORE_CURRENT)) {
    saved_current = persist_read_int(STORE_CURRENT);
  }
  /*  APP_LOG(APP_LOG_LEVEL_DEBUG, "Reading config from phone"); */
  
  window = window_create();
  window_set_window_handlers(window, (WindowHandlers) {
      .load = window_load,
        .unload = window_unload,
  });

  timer_window = window_create();
  window_set_window_handlers(timer_window, (WindowHandlers) {
      .load = timer_window_load,
        .appear = timer_window_appear,
        .disappear = timer_window_disappear,
        .unload = timer_window_unload,
  });

  confirm_window = window_create();
  window_set_click_config_provider(confirm_window, confirm_click_provider);
  window_set_window_handlers(confirm_window, (WindowHandlers) {
      .load = confirm_window_load,
        .unload = confirm_window_unload,
  });

  window_stack_push(window, true);

  /* Reouvre directement l'infusion sans passer par la selection du menu. */
  if(restore_saved_session()) {
    window_stack_push(timer_window, false);
  } else {
    /* Nothing to reopen: forget the wakeup, a new brew starts normally. */
    launched_by_wakeup = false;

    if(saved_current >= 0 && saved_current < num_entries) {
      /* Highlight the last tea used, ready for a new brew. */
      menu_layer_set_selected_index(menu_layer,
        (MenuIndex){.row = saved_current, .section = 0},
        MenuRowAlignCenter, false);
    }
  }
}

static void deinit(void) {
  window_stack_pop_all(false);
  window_destroy(window);
  window_destroy(timer_window);
  window_destroy(confirm_window);
  persist_write_int(STORE_CURRENT, selected_entry);
}

int main(void) {
  init();


  app_event_loop();
  deinit();
}
