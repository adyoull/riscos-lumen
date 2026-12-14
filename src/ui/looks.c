/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* looks.c: a look is the tone and colour part of a recipe (no geometry),
   as text. Copy and Paste carry one between photos; a preset is a named
   one, a file in Lumen's Presets directory (presets.h), shared by every
   library. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "fsys.h"
#include "presets.h"
#include "ui.h"

static char clip[2048];
static int have_clip;
static cat_preset *presets;

/* The desktop's clipboard (the RISC OS clipboard protocol, as in the
   Style Guide's "Cut and paste"): Copy adjustments also claims it, so
   the look can be pasted into Edit, StrongED, a blog post... as text.
   Message_ClaimEntity (15) with flag 4 says we hold it; another task's
   claim takes it away. Message_DataRequest (16) asks for it: we answer
   with Message_DataSave (1) of a text file; its Message_DataSaveAck (2)
   says where; we write it there and send Message_DataLoad (3). */
#define Message_ClaimEntity 15
#define Message_DataRequest 16
#define CLAIM_CLIPBOARD 4
static int own_clipboard, save_ref;

static void claim_clipboard (void)
{
  int m[6];
  if (!clip[0])
    return;
  m[0] = 24; m[3] = 0; m[4] = Message_ClaimEntity; m[5] = CLAIM_CLIPBOARD;
  if (!_swix (Wimp_SendMessage, _INR (0, 2), User_Message, m, 0))
    own_clipboard = 1;
}

int looks_clipboard_message (int *b)
{
  if (b[4] == Message_ClaimEntity)
    {
      if (b[1] != app_task () && (b[5] & CLAIM_CLIPBOARD))
        own_clipboard = 0;
      return 1;
    }
  if (b[4] == Message_DataRequest)
    {
      int m[16];
      if (!own_clipboard || !(b[9] & CLAIM_CLIPBOARD))
        return 1;
      memset (m, 0, sizeof m);
      m[0] = 64; m[3] = b[2]; m[4] = 1;          /* Message_DataSave */
      m[5] = b[5]; m[6] = b[6]; m[7] = b[7]; m[8] = b[8];
      m[9] = (int) strlen (clip); m[10] = 0xFFF;
      snprintf ((char *) &m[11], 20, "Adjustments");
      if (!_swix (Wimp_SendMessage, _INR (0, 2), User_Message, m, b[1]))
        save_ref = m[2];
      return 1;
    }
  return 0;
}

/* Message_DataSaveAck: 1 if it answers our clipboard's DataSave. */
int looks_clipboard_save_ack (int *b)
{
  FILE *f;
  char path[200];
  if (!save_ref || b[3] != save_ref)
    return 0;
  save_ref = 0;
  snprintf (path, sizeof path, "%s", (const char *) &b[11]);
  f = fopen (path, "w");
  if (!f)
    return 1;
  fputs (clip, f);
  fclose (f);
  fsys_settype (path, 0xFFF);
  b[3] = b[2]; b[4] = 3;                         /* Message_DataLoad */
  b[9] = (int) strlen (clip);
  _swix (Wimp_SendMessage, _INR (0, 2), User_Message_Recorded, b, b[1]);
  return 1;
}

int looks_owns_clipboard (void)
{
  return own_clipboard;
}

void looks_copy_viewer (void)
{
  if (!viewer_item ())
    return;
  viewer_look (clip, sizeof clip);
  have_clip = 1;
  claim_clipboard ();
}

void looks_copy_selection (void)
{
  cat_id *ids;
  char text[RECIPE_TEXT_MAX];
  recipe r;
  int n = browser_selection (&ids);
  if (n > 0 && cat_get_recipe (lib_cat (app_library ()), ids[0], text, sizeof text) == 0)
    {
      recipe_parse (&r, text);
      recipe_format_look (&r, clip, sizeof clip);
      have_clip = 1;
      claim_clipboard ();
    }
  free (ids);
}

const char *looks_clip (void)
{
  return have_clip ? clip : NULL;
}

void looks_apply_selection (const char *look)
{
  cat_id *ids;
  int n = browser_selection (&ids), k;
  if (n > 0 && cat_apply_look (lib_cat (app_library ()), ids, n, look) == 0)
    {
      lib_thumbs_changed (app_library ());
      browser_after_change ();
      for (k = 0; k < n; k++)
        viewer_reload (ids[k]);
    }
  free (ids);
}

void looks_turn_selection (int op)
{
  cat_id *ids;
  int n = browser_selection (&ids), k;
  if (n > 0 && cat_turn (lib_cat (app_library ()), ids, n, op) == 0)
    {
      lib_thumbs_changed (app_library ());
      browser_after_change ();
      for (k = 0; k < n; k++)
        viewer_reload (ids[k]);
    }
  free (ids);
}

void looks_presets_dir (void)
{
  char d[1024];
  app_choices_file (d, sizeof d, "Presets");
  presets_set_dir (d);
}

int looks_presets (cat_preset **out)
{
  int n = 0;
  if (!presets_dir ()[0])
    looks_presets_dir ();
  /* A library's own (from before 0.0.38, or an imported one's) move to
     the directory the first time they're seen. */
  if (app_library ())
    presets_take_from (lib_cat (app_library ()));
  free (presets);
  presets = NULL;
  if (presets_list (&presets, &n))
    n = 0;
  *out = presets;
  return n;
}

int looks_save_preset (const char *name)
{
  char text[RECIPE_TEXT_MAX];
  if (!name[0] || !viewer_item ())
    return -1;
  viewer_look (text, sizeof text);
  if (!presets_dir ()[0])
    looks_presets_dir ();
  return presets_save (name, text);
}

void looks_delete_preset (const char *name)
{
  presets_delete (name);
}

int looks_preset_dropped (const char *path, int type)
{
  char name[48], look[16], msg[160];
  if (type != FT_TEXT || presets_read_file (path, name, sizeof name, look, sizeof look))
    return 0;
  if (!presets_dir ()[0])
    looks_presets_dir ();
  if (presets_add_file (path))
    app_report ("The preset couldn't be saved in Lumen's Choices.");
  else
    {
      snprintf (msg, sizeof msg, "Preset '%s' added: it's on the Presets menu in the Viewer.", name);
      activity_log (ACT_OTHER, "Added preset %s", name);
      app_inform (msg);
    }
  return 1;
}
