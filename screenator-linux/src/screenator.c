/* 
 * Gromit-MPX -- a program for painting on the screen
 * Screenator -- a vibe-coded screen annotation tool based on Gromit-MPX 1.4.2
 * Screenator Copyright (C) 2026 Mahmoud Alnaanah <malnaanah@gmail.com>
 *
 *
 * Gromit Copyright (C) 2000 Simon Budig <Simon.Budig@unix-ag.org>
 *
 * Gromit-MPX Copyright (C) 2009,2010 Christian Beier <dontmind@freeshell.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 *
 */

#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <pango/pangocairo.h>

#include "callbacks.h"
#include "config.h"
#include "input.h"
#include "screenator.h"
#include "build-config.h"

#include "../../assets/linux/paint_cursor.xpm"
#include "../../assets/linux/text_cursor.xpm"
#include "../../assets/bucket_cursor.xpm"

static cairo_t *paper_vector_context (ScreenatorData *data,
				      ScreenatorPaperDocument *doc,
				      guint index, ScreenatorPaperPage *page);
static void paper_record_stroke (ScreenatorData *data,
				 ScreenatorDeviceData *devdata);
static void paper_record_line_shape (ScreenatorData *data,
				     const ScreenatorLine *line);
static void paper_record_frame_shape (ScreenatorData *data,
				      const ScreenatorFrameShape *shape);
static void paper_record_star (ScreenatorData *data,
			       const ScreenatorStar *star);
static void paper_record_triangle (ScreenatorData *data,
				   const ScreenatorTriangle *triangle);
static void paper_record_spline (ScreenatorData *data, GArray *nodes);

/* Build the eraser cursor from the configured eraser width.  The ring is a
 * little larger than the erasing circle so it stays visible, and the hotspot
 * sits in its centre.  Recreating the cursor whenever the size changes keeps
 * the visible ring and the erased area identical. */
void update_eraser_cursor (ScreenatorData *data)
{
  guint width = CLAMP (data->eraser_width, 4, 128);
  gdouble scale = screenator_paper_window_scale (data);
  gint effective_width;
  gint dim;
  cairo_surface_t *surface;
  cairo_t *cr;
  GdkPixbuf *pixbuf;
  GdkCursor *cursor;

  if (!data->display)
    return;

  if (scale < 0.05)
    scale = 1.0;

  /* Window mode scales the erased area with the paper.  The cursor must use
   * the same scale or it no longer matches the eraser. */
  effective_width = MAX (4, (gint) round (width * scale));
  effective_width = MIN (effective_width, 256);
  dim = effective_width + 2;
  data->eraser_cursor_scale = scale;

  surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, dim, dim);
  cr = cairo_create (surface);

  /* White ring below a thin black ring, so the cursor is visible on both
   * light and dark backgrounds. */
  cairo_set_line_width (cr, MAX (1.0, 2.0 * scale));
  cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.9);
  cairo_arc (cr, dim / 2.0, dim / 2.0, effective_width / 2.0, 0, 2 * G_PI);
  cairo_stroke (cr);
  cairo_set_line_width (cr, MAX (1.0, scale));
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.9);
  cairo_arc (cr, dim / 2.0, dim / 2.0, effective_width / 2.0, 0, 2 * G_PI);
  cairo_stroke (cr);

  cairo_destroy (cr);
  pixbuf = gdk_pixbuf_get_from_surface (surface, 0, 0, dim, dim);
  cairo_surface_destroy (surface);

  if (!pixbuf)
    return;

  cursor = gdk_cursor_new_from_pixbuf (data->display, pixbuf,
				       dim / 2, dim / 2);
  g_object_unref (pixbuf);

  if (data->erase_cursor)
    g_object_unref (data->erase_cursor);
  data->erase_cursor = cursor;
}



ScreenatorPaintContext *paint_context_new (ScreenatorData *data, 
				       ScreenatorPaintType type,
				       GdkRGBA *paint_color, 
				       guint width,
				       guint arrowsize,
				       guint minwidth)
{
  ScreenatorPaintContext *context;

  context = g_malloc (sizeof (ScreenatorPaintContext));

  context->type = type;
  context->width = width;
  context->arrowsize = arrowsize;
  context->minwidth = minwidth;
  context->paint_color = paint_color;

  
  context->paint_ctx = cairo_create (data->backbuffer);

  gdk_cairo_set_source_rgba(context->paint_ctx, paint_color);
  if(!data->composited)
    cairo_set_antialias(context->paint_ctx, CAIRO_ANTIALIAS_NONE);
  cairo_set_line_width(context->paint_ctx, width);
  cairo_set_line_cap(context->paint_ctx, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(context->paint_ctx, CAIRO_LINE_JOIN_ROUND);
  
  if (type == SCREENATOR_ERASER)
    cairo_set_operator(context->paint_ctx, CAIRO_OPERATOR_CLEAR);
  else
    if (type == SCREENATOR_RECOLOR)
      cairo_set_operator(context->paint_ctx, CAIRO_OPERATOR_ATOP);
    else /* SCREENATOR_PEN, SCREENATOR_TEXT or SCREENATOR_SHAPE */
      cairo_set_operator(context->paint_ctx, CAIRO_OPERATOR_OVER);

  return context;
}


/* Rebind one paint context to the current backbuffer after it was resized. */
static void
paint_context_rebind (ScreenatorData *data, ScreenatorPaintContext *context)
{
  if (!context)
    return;

  if (context->paint_ctx)
    cairo_destroy (context->paint_ctx);

  context->paint_ctx = cairo_create (data->backbuffer);
  gdk_cairo_set_source_rgba (context->paint_ctx, context->paint_color);
  if (!data->composited)
    cairo_set_antialias (context->paint_ctx, CAIRO_ANTIALIAS_NONE);
  cairo_set_line_width (context->paint_ctx, context->width);
  cairo_set_line_cap (context->paint_ctx, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (context->paint_ctx, CAIRO_LINE_JOIN_ROUND);

  if (context->type == SCREENATOR_ERASER)
    cairo_set_operator (context->paint_ctx, CAIRO_OPERATOR_CLEAR);
  else if (context->type == SCREENATOR_RECOLOR)
    cairo_set_operator (context->paint_ctx, CAIRO_OPERATOR_ATOP);
  else
    cairo_set_operator (context->paint_ctx, CAIRO_OPERATOR_OVER);
}

/* Window mode can be taller than the screen.  Extend the drawing buffer so
 * the whole window is a real paper viewport, not a fixed screen rectangle. */
void
screenator_resize_drawing_buffer (ScreenatorData *data, gint width, gint height)
{
  cairo_surface_t *surface;
  cairo_t *cr;
  GHashTableIter it;
  gpointer value;
  gint i;

  if (!data || width <= 0 || height <= 0 || !data->backbuffer)
    return;

  if (cairo_image_surface_get_width (data->backbuffer) == width &&
      cairo_image_surface_get_height (data->backbuffer) == height)
    return;

  surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
  if (cairo_surface_status (surface) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy (surface);
      return;
    }

  cr = cairo_create (surface);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface (cr, data->backbuffer, 0, 0);
  cairo_paint (cr);
  cairo_destroy (cr);

  cairo_surface_destroy (data->backbuffer);
  data->backbuffer = surface;

  for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
    {
      if (data->undobuffer[i])
	cairo_surface_destroy (data->undobuffer[i]);
      data->undobuffer[i] =
	cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
    }

  data->undo_history_initialized = TRUE;
  screenator_undo_history_discard_inactive (data);
  reset_undo_history (data);

  paint_context_rebind (data, data->default_pen);
  paint_context_rebind (data, data->default_eraser);
  paint_context_rebind (data, data->default_text);
  paint_context_rebind (data, data->default_shape);
  paint_context_rebind (data, data->default_marker);

  if (data->tool_config)
    {
      g_hash_table_iter_init (&it, data->tool_config);
      while (g_hash_table_iter_next (&it, NULL, &value))
	{
	  if (value == data->default_pen || value == data->default_eraser ||
	      value == data->default_text || value == data->default_shape ||
	      value == data->default_marker)
	    continue;

	  paint_context_rebind (data, (ScreenatorPaintContext *) value);
	}
    }
}

/*
 * Apply the pen settings chosen in the icon menu (thickness, colour and
 * opacity) to the default pen.  Called after the pen has been created and
 * whenever it is recreated, so the settings survive a restart and a screen
 * size change.
 */
static void
set_context_opacity (ScreenatorPaintContext *context, gdouble opacity)
{
  if (!context ||
      (context->type != SCREENATOR_PEN &&
       context->type != SCREENATOR_TEXT &&
       context->type != SCREENATOR_SHAPE))
    return;

  context->paint_color->alpha = opacity;
  gdk_cairo_set_source_rgba (context->paint_ctx, context->paint_color);
}


/* The width, colour and opacity chosen in the icon menu are global drawing
 * settings and apply to every pen tool, including the ones defined in
 * screenator.cfg, and to the Text and Shape tools.  Only the pen type and arrow
 * size stay per tool.  The Marker keeps its own fixed style and is therefore
 * not part of this list. */
static void
apply_pen_style (ScreenatorData *data, ScreenatorPaintContext *context)
{
  if (!context ||
      (context->type != SCREENATOR_PEN &&
       context->type != SCREENATOR_TEXT &&
       context->type != SCREENATOR_SHAPE))
    return;

  context->width = data->pen_width;
  context->paint_color->red = data->pen_color.red;
  context->paint_color->green = data->pen_color.green;
  context->paint_color->blue = data->pen_color.blue;
  set_context_opacity (context, data->opacity);
  if (context->type == SCREENATOR_PEN || context->type == SCREENATOR_SHAPE)
    cairo_set_line_width (context->paint_ctx, context->width);
}


static void
apply_pen_style_to_pens (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  apply_pen_style (data, data->default_pen);
  apply_pen_style (data, data->default_text);
  apply_pen_style (data, data->default_shape);

  if (!data->tool_config)
    return;

  g_hash_table_iter_init (&it, data->tool_config);
  while (g_hash_table_iter_next (&it, NULL, &value))
    apply_pen_style (data, (ScreenatorPaintContext *) value);
}


void apply_pen_settings (ScreenatorData *data)
{
  if (!data->default_pen)
    return;

  apply_pen_style_to_pens (data);

  /* The Marker uses the current line colour at half opacity and keeps its
   * fixed width. */
  if (data->default_marker)
    {
      data->marker_color.red = data->pen_color.red;
      data->marker_color.green = data->pen_color.green;
      data->marker_color.blue = data->pen_color.blue;
      data->marker_color.alpha = data->marker_opacity;
      gdk_cairo_set_source_rgba (data->default_marker->paint_ctx,
				 &data->marker_color);
    }

  /* The eraser size is a setting of its own and does not follow the pen
   * width. */
  if (data->default_eraser)
    {
      data->default_eraser->width = data->eraser_width;
      cairo_set_line_width (data->default_eraser->paint_ctx,
			    data->eraser_width);
    }

  /* Restore the tool that was selected from the icon menu. */
  switch (data->pen_tool)
    {
    case 1:
      data->forced_context = data->default_pen;
      data->default_pen->arrowsize = 0;
      break;
    case 2:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_ARROW;
      break;
    case 3:
      data->forced_context = data->default_eraser;
      break;
    case 4:
      data->forced_context = data->default_text;
      break;
    case 5:
      /* The rectangle tool was removed; a saved rectangle selection falls
       * back to the rounded rectangle, whose roundness can be zero. */
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_ROUNDED_RECTANGLE;
      break;
    case 6:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_ELLIPSE;
      break;
    case 7:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_ROUNDED_RECTANGLE;
      break;
    case 8:
      /* The angled line was merged into the line tool. */
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_LINE;
      break;
    case 9:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_LINE;
      break;
    case 10:
      /* The angled arrow was merged into the arrow tool. */
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_ARROW;
      break;
    case 11:
      data->forced_context = data->default_marker;
      break;
    case 12:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_SPLINE;
      break;
    case 13:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_BUCKET;
      break;
    case 14:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_STAR;
      break;
    case 15:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_TRIANGLE;
      break;
    case 16:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_MATH;
      break;
    case 17:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_BARS;
      break;
    case 18:
      data->forced_context = data->default_shape;
      data->shape_type = SCREENATOR_SHAPE_RANDOM;
      break;
    default:
      data->forced_context = NULL;
      break;
    }

  /* The indicator shows the line colour, thickness and opacity. */
  update_settings_indicator (data);
}


/* Change the drawing opacity and make it take effect immediately. */
void set_pen_opacity (ScreenatorData *data, gdouble opacity)
{
  if (opacity < 0.0)
    opacity = 0.0;
  if (opacity > 1.0)
    opacity = 1.0;

  data->opacity = opacity;

  if (data->default_pen)
    apply_pen_style_to_pens (data);

  update_settings_indicator (data);
}


void paint_context_print (gchar *name, 
			  ScreenatorPaintContext *context)
{
  g_printerr ("Tool name: \"%-20s\": ", name);
  switch (context->type)
  {
    case SCREENATOR_PEN:
      g_printerr ("Pen,     "); break;
    case SCREENATOR_ERASER:
      g_printerr ("Eraser,  "); break;
    case SCREENATOR_RECOLOR:
      g_printerr ("Recolor, "); break;
    case SCREENATOR_TEXT:
      g_printerr ("Text,    "); break;
    case SCREENATOR_SHAPE:
      g_printerr ("Shape,   "); break;
    default:
      g_printerr ("UNKNOWN, "); break;
  }

  g_printerr ("width: %3d, ", context->width);
  g_printerr ("minwidth: %3d, ", context->minwidth);
  g_printerr ("arrowsize: %.2f, ", context->arrowsize);
  g_printerr ("color: %s\n", gdk_rgba_to_string(context->paint_color));
}


void paint_context_free (ScreenatorPaintContext *context)
{
  cairo_destroy(context->paint_ctx);
  g_free (context);
}


/* Screen-to-page translation used by both the vector recording and the
 * erase mask.  Keeping this in one place makes an eraser bite exactly the
 * same place in the exported PDF as it does on screen. */
static void
paper_page_content_offset (ScreenatorData *data, ScreenatorPaperDocument *doc,
			   guint index, ScreenatorPaperPage *page,
			   gint *offset_x, gint *offset_y)
{
  gint origin_x, origin_y;
  gboolean continuous = data->paper_continuous_scroll &&
			doc->pdf_stack_height > 0;

  if (continuous)
    {
      origin_x = page->style == SCREENATOR_PAPER_PDF
	? 0 : MAX (0, ((gint) data->width - page->canvas_width) / 2);
      *offset_x = page->view_x - origin_x;

      /* Vector recording uses screen coordinates.  The page top is at
       * (top - scroll) on screen, so page-local coordinates require the
       * opposite offset. */
      *offset_y = doc->pdf_page_tops && index < doc->pdf_page_tops->len
	? -(g_array_index (doc->pdf_page_tops, gint, index) -
	    doc->pdf_scroll_y) : 0;
    }
  else
    {
      origin_x = MAX (0, ((gint) data->width - page->canvas_width) / 2);
      origin_y = MAX (0, ((gint) data->height - page->canvas_height) / 2);
      *offset_x = page->view_x - origin_x;
      *offset_y = page->view_y - origin_y;
    }
}

static void
paper_page_content_transform (ScreenatorData *data,
			      ScreenatorPaperDocument *doc, guint index,
			      ScreenatorPaperPage *page, cairo_t *cr)
{
  gint offset_x, offset_y;

  paper_page_content_offset (data, doc, index, page, &offset_x, &offset_y);
  cairo_translate (cr, offset_x, offset_y);
  cairo_rectangle (cr, 0, 0, page->canvas_width, page->canvas_height);
  cairo_clip (cr);
}

/* Context for recording vector annotations on one paper page.  Drawing uses
 * screen coordinates; the context translates them to page coordinates. */
static cairo_t *
paper_vector_context (ScreenatorData *data, ScreenatorPaperDocument *doc,
		      guint index, ScreenatorPaperPage *page)
{
  cairo_rectangle_t extents;
  cairo_t *cr;

  if (!data || !doc || !page || !page->vector_valid)
    return NULL;

  if (!page->canvas_width || !page->canvas_height)
    {
      /* A PDF page can be drawn on before its first background render has
       * established the page pixel size.  Seed the canvas so the operation is
       * still recorded as vector; the render completion path scales the
       * recording to the final page size. */
      if (page->style == SCREENATOR_PAPER_PDF)
	{
	  page->canvas_width = MAX (1, (gint) data->width);
	  page->canvas_height = MAX (1, (gint) data->height);
	  page->pdf_width = page->canvas_width;
	  page->pdf_height = page->canvas_height;
	}
      else
	{
	  paper_size_dimensions (data, &page->canvas_width,
				 &page->canvas_height, &page->pdf_width,
				 &page->pdf_height);
	}

      if (g_getenv ("SCREENATOR_VECTOR_DEBUG"))
	g_printerr ("VECTOR: initialised canvas for page style %d (%dx%d)\n",
		    page->style, page->canvas_width, page->canvas_height);
    }

  if (!page->vector)
    {
      extents.x = 0;
      extents.y = 0;
      extents.width = page->canvas_width;
      extents.height = page->canvas_height;
      page->vector = cairo_recording_surface_create (
	CAIRO_CONTENT_COLOR_ALPHA, &extents);
      if (cairo_surface_status (page->vector) != CAIRO_STATUS_SUCCESS)
	{
	  cairo_surface_destroy (page->vector);
	  page->vector = NULL;
	  /* Leave the page eligible for another recording attempt; a transient
	   * Cairo failure must not force bitmap export for the rest of the page. */
	  return NULL;
	}
    }

  cr = cairo_create (page->vector);
  paper_page_content_transform (data, doc, index, page, cr);
  return cr;
}

/* Add a straight eraser path.  The eraser is not smoothed on screen, so the
 * mask must follow the same polyline. */
static void
paper_add_straight_path (cairo_t *cr, GList *points)
{
  GList *p;
  ScreenatorStrokeCoordinate *first;

  if (!cr || !points)
    return;

  first = points->data;
  cairo_move_to (cr, first->x, first->y);
  for (p = points->next; p; p = p->next)
    {
      ScreenatorStrokeCoordinate *point = p->data;

      cairo_line_to (cr, point->x, point->y);
    }
  if (!points->next)
    cairo_line_to (cr, first->x + 0.01, first->y + 0.01);
}

/* Bake an eraser stroke into the page's vector recording.  The drawing stays
 * vector (and text stays text); only a small alpha mask is attached to the
 * recording.  Doing this at erase time means later strokes are not affected
 * by the old erase mask.
 *
 * The mask is only created when the path really intersects existing vector
 * ink.  An eraser stroke over empty space therefore leaves the page entirely
 * vector, with no mask image in the saved PDF. */
static void
paper_bake_erase_mask (ScreenatorData *data, ScreenatorPaperDocument *doc,
		       guint index, ScreenatorPaperPage *page, GList *points)
{
  cairo_rectangle_t extents;
  cairo_surface_t *mask, *masked;
  cairo_t *cr;
  gdouble ink_x, ink_y, ink_width, ink_height;
  gdouble path_x0, path_y0, path_x1, path_y1;
  gint offset_x, offset_y, line_width;
  GList *p;
  ScreenatorStrokeCoordinate *first;

  if (!data || !doc || !page || !points ||
      !page->vector || !page->vector_valid)
    return;

  if (!cairo_recording_surface_get_extents (page->vector, &extents) ||
      extents.width <= 0 || extents.height <= 0)
    return;

  cairo_recording_surface_ink_extents (page->vector, &ink_x, &ink_y,
				       &ink_width, &ink_height);
  if (ink_width <= 0 || ink_height <= 0)
    return;

  first = points->data;
  line_width = MAX (1, first->width);
  paper_page_content_offset (data, doc, index, page,
			     &offset_x, &offset_y);

  path_x0 = path_x1 = first->x + offset_x;
  path_y0 = path_y1 = first->y + offset_y;
  for (p = points->next; p; p = p->next)
    {
      ScreenatorStrokeCoordinate *point = p->data;
      gdouble x = point->x + offset_x;
      gdouble y = point->y + offset_y;

      path_x0 = MIN (path_x0, x);
      path_x1 = MAX (path_x1, x);
      path_y0 = MIN (path_y0, y);
      path_y1 = MAX (path_y1, y);
    }

  path_x0 -= line_width / 2.0;
  path_y0 -= line_width / 2.0;
  path_x1 += line_width / 2.0;
  path_y1 += line_width / 2.0;

  if (path_x1 < ink_x || path_y1 < ink_y ||
      path_x0 > ink_x + ink_width || path_y0 > ink_y + ink_height)
    return;

  mask = cairo_image_surface_create (CAIRO_FORMAT_A8,
				     (gint) ceil (extents.width),
				     (gint) ceil (extents.height));
  if (cairo_surface_status (mask) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy (mask);
      return;
    }

  cr = cairo_create (mask);
  cairo_set_source_rgba (cr, 1, 1, 1, 1);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
  paper_page_content_transform (data, doc, index, page, cr);
  paper_add_straight_path (cr, points);
  cairo_stroke (cr);
  cairo_destroy (cr);
  cairo_surface_flush (mask);

  masked = cairo_recording_surface_create (CAIRO_CONTENT_COLOR_ALPHA, &extents);
  if (cairo_surface_status (masked) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy (masked);
      cairo_surface_destroy (mask);
      return;
    }

  cr = cairo_create (masked);
  cairo_set_source_surface (cr, page->vector, 0, 0);
  cairo_mask_surface (cr, mask, 0, 0);
  cairo_destroy (cr);

  cairo_surface_destroy (page->vector);
  page->vector = masked;
  page->vector_valid = TRUE;
  cairo_surface_destroy (mask);
}

static void
paper_record_stroke (ScreenatorData *data, ScreenatorDeviceData *devdata)
{
  ScreenatorPaperDocument *doc;
  ScreenatorPaintContext *context;
  GdkRGBA color;
  GList *points;
  gboolean erase, continuous;
  guint i;

  if (!data || !devdata || data->paper == SCREENATOR_PAPER_NONE ||
      !devdata->coordlist)
    return;

  doc = data->paper_docs[data->paper];
  if (!doc || !doc->pages)
    return;

  context = devdata->cur_context;
  erase = context && context->type == SCREENATOR_ERASER;
  color = context && context->paint_color
    ? *context->paint_color : data->pen_color;
  continuous = data->paper_continuous_scroll && doc->pdf_stack_height > 0;
  points = g_list_reverse (g_list_copy (devdata->coordlist));

  for (i = 0; i < doc->pages->len; i++)
    {
      ScreenatorPaperPage *page =
	&g_array_index (doc->pages, ScreenatorPaperPage, i);
      GList *p;
      cairo_t *cr;

      if (!continuous && i != doc->page)
	continue;

      /* Erasing never writes a CLEAR operation into the vector recording:
       * Cairo would turn the whole page into an image.  Instead, bake a
       * small alpha mask into the recording only when this stroke actually
       * covered ink.  A miss leaves the vector layer completely untouched. */
      if (erase)
	{
	  if (page->erase_hit)
	    paper_bake_erase_mask (data, doc, i, page, points);
	  continue;
	}

      cr = paper_vector_context (data, doc, i, page);
      if (!cr)
	continue;

      gdk_cairo_set_source_rgba (cr, &color);
      cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
      cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
      cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
      cairo_set_line_width (cr, MAX (1, ((ScreenatorStrokeCoordinate *)
					points->data)->width));

      /* One continuous path keeps a translucent stroke from compositing the
       * round cap of every segment on top of the next segment.  That was
       * showing as darker dots at the joins in saved PDFs.
       *
       * The Pen tool is smoothed on screen with quadratic curves between
       * consecutive sample midpoints.  Record the same path here, including
       * the short final segment drawn when the button is released, so the PDF
       * matches the screen instead of using a visibly angular polyline. */
      {
	ScreenatorStrokeCoordinate *first = points->data;
	ScreenatorStrokeCoordinate *previous = first;
	gboolean single = (points->next == NULL);
	gboolean smooth = context && context->type == SCREENATOR_PEN;

	cairo_move_to (cr, first->x, first->y);
	if (smooth)
	  {
	    for (p = points->next; p; p = p->next)
	      {
		ScreenatorStrokeCoordinate *point = p->data;
		gdouble midx = (previous->x + point->x) / 2.0;
		gdouble midy = (previous->y + point->y) / 2.0;

		cairo_curve_to (cr, point->x, point->y,
				point->x, point->y, midx, midy);
		previous = point;
	      }

	    if (single)
	      cairo_line_to (cr, first->x + 0.01, first->y + 0.01);
	    else
	      cairo_line_to (cr, previous->x, previous->y);
	  }
	else
	  {
	    for (p = points->next; p; p = p->next)
	      {
		ScreenatorStrokeCoordinate *point = p->data;

		cairo_line_to (cr, point->x, point->y);
	      }
	    if (single)
	      cairo_line_to (cr, first->x + 0.01, first->y + 0.01);
	  }
	cairo_stroke (cr);
      }

      cairo_destroy (cr);
    }

  /* The hit flags belong to this stroke only. */
  for (i = 0; i < doc->pages->len; i++)
    {
      ScreenatorPaperPage *page =
	&g_array_index (doc->pages, ScreenatorPaperPage, i);

      page->erase_hit = FALSE;
    }

  g_list_free (points);
}

void coord_list_prepend (ScreenatorData *data, 
			 GdkDevice* dev, 
			 gint x, 
			 gint y, 
			 gint width)
{
  /* get the data for this device */
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);

  ScreenatorStrokeCoordinate *point;

  point = g_malloc (sizeof (ScreenatorStrokeCoordinate));
  point->x = x;
  point->y = y;
  point->width = width;

  devdata->coordlist = g_list_prepend (devdata->coordlist, point);
}


void coord_list_free (ScreenatorData *data, 
		      GdkDevice* dev)
{
  /* get the data for this device */
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);

  GList *ptr;

  if (data->paper != SCREENATOR_PAPER_NONE)
    paper_record_stroke (data, devdata);

  ptr = devdata->coordlist;

  while (ptr)
    {
      g_free (ptr->data);
      ptr = ptr->next;
    }

  g_list_free (devdata->coordlist);

  devdata->coordlist = NULL;
}


gboolean coord_list_get_arrow_param (ScreenatorData *data,
				     GdkDevice  *dev,
				     gint        search_radius,
				     gint       *ret_width,
				     gfloat     *ret_direction)
{
  gint x0, y0, r2, dist;
  gboolean success = FALSE;
  ScreenatorStrokeCoordinate  *cur_point, *valid_point;
  /* get the data for this device */
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);
  GList *ptr = devdata->coordlist;
  gfloat width;

  valid_point = NULL;

  if (ptr)
    {
      cur_point = ptr->data;
      x0 = cur_point->x;
      y0 = cur_point->y;
      r2 = search_radius * search_radius;
      dist = 0;

      while (ptr && dist < r2)
        {
          ptr = ptr->next;
          if (ptr)
            {
              cur_point = ptr->data;
              dist = (cur_point->x - x0) * (cur_point->x - x0) +
                     (cur_point->y - y0) * (cur_point->y - y0);
              width = cur_point->width * devdata->cur_context->arrowsize;
              if (width * 2 <= dist &&
                  (!valid_point || valid_point->width < cur_point->width))
                valid_point = cur_point;
            }
        }

      if (valid_point)
        {
          *ret_width = MAX (valid_point->width * devdata->cur_context->arrowsize,
                            2);
          *ret_direction = atan2 (y0 - valid_point->y, x0 - valid_point->x);
          success = TRUE;
        }
    }

  return success;
}


void hide_window (ScreenatorData *data)
{
  if (!data->hidden)
    {
      /* save grab state of each device */
      GHashTableIter it;
      gpointer value;
      ScreenatorDeviceData* devdata; 
      g_hash_table_iter_init (&it, data->devdatatable);
      while (g_hash_table_iter_next (&it, NULL, &value)) 
        {
          devdata = value;
          devdata->was_grabbed = devdata->is_grabbed;
        }
      data->hidden = 1;
      screenator_refresh_visibility_icon (data);
      release_grab (data, NULL); /* release all */
      gtk_widget_hide (data->win);

      if(data->debug)
        g_printerr ("DEBUG: Hiding window.\n");
    }
}


/* Keep the floating icon above the annotation window.
 *
 * The annotation window covers the whole screen and, on X11, it takes the
 * clicks for every pixel it covers.  It is transparent, so an icon below it
 * still looks visible but cannot be clicked any more.  Whenever the
 * annotation window is raised, the icon has to be raised again. */
void raise_icon_window (ScreenatorData *data)
{
  GdkWindow *icon_window;

  /* The Paper Drawing toolbar is part of the paper, so keep it above the
   * full-screen annotation window. */
  if (data->paper_top_bar && gtk_widget_get_visible (data->paper_top_bar))
    {
      GdkWindow *bar_window =
	gtk_widget_get_window (data->paper_top_bar);

      if (bar_window)
	gdk_window_raise (bar_window);
    }

  /* The settings indicator sits to the left of the icon and has to stay above
   * the annotation window as well. */
  if (data->settings_win && gtk_widget_get_visible (data->settings_win))
    {
      GdkWindow *settings_window = gtk_widget_get_window (data->settings_win);

      if (settings_window)
	gdk_window_raise (settings_window);
    }

  if (data->icon_win && gtk_widget_get_visible (data->icon_win))
    {
      icon_window = gtk_widget_get_window (data->icon_win);
      if (icon_window)
	gdk_window_raise (icon_window);
    }

  /* The dialog is modal and stays above the icon and the settings ring even
   * when either of them is raised again. */
  if (data->top_dialog)
    {
      GdkWindow *dialog_window = gtk_widget_get_window (data->top_dialog);

      if (dialog_window)
	gdk_window_raise (dialog_window);
    }
}


void show_window (ScreenatorData *data)
{
  if (data->hidden)
    {
      gtk_widget_show (data->win);
      data->hidden = 0;
      screenator_refresh_visibility_icon (data);

      /* restore grab state of each device */
      GHashTableIter it;
      gpointer value;
      ScreenatorDeviceData* devdata; 
      g_hash_table_iter_init (&it, data->devdatatable);
      while (g_hash_table_iter_next (&it, NULL, &value)) 
        {
          devdata = value;
          if(devdata->was_grabbed)
            acquire_grab (data, devdata->device);
        }
      if(data->debug)
        g_printerr ("DEBUG: Showing window.\n");
    }
  gdk_window_raise (gtk_widget_get_window(data->win));

  /* The icon has to stay on top of the annotation window, otherwise the
   * annotation window swallows the clicks meant for the icon. */
  raise_icon_window (data);

  /* A paper is the active window and keeps the keyboard focus. */
  if (data->paper != SCREENATOR_PAPER_NONE)
    paper_take_focus (data);
}



void toggle_visibility (ScreenatorData *data)
{
  GdkWindow *window = data->win ? gtk_widget_get_window (data->win) : NULL;

  data->hide_drawings = !data->hide_drawings;
  screenator_refresh_visibility_icon (data);

  if (window)
    {
      GdkRectangle rect = { 0, 0, data->width,
                            cairo_image_surface_get_height (data->backbuffer) };
      screenator_invalidate_rect (data, &rect);
    }
}

/* Keep the menu, shortcut and toolbar actions on the same visibility state. */
void toggle_drawings_visibility (ScreenatorData *data)
{
  toggle_visibility (data);
}


/* ------------------------------------------------------------------
 * Paper Drawing
 * ------------------------------------------------------------------ */

/* The colours and the spacing come from assets/ruled-page.pdf and
 * assets/graph-page.pdf: blue ruled lines about 8.5 mm apart and a grey 5 mm
 * grid, which is 32 px and 20 px on a 96 dpi screen.  The first line is one
 * spacing away from the edge, like the margin of a paper page. */
#define PAPER_RULED_SPACING 32
#define PAPER_GRAPH_SPACING 20

/* Draw only the ruled/graph lines of one page.  The caller fills the paper
 * white first. */
void
draw_paper_pattern (cairo_t *cr, ScreenatorPaperType paper,
		    gint width, gint height)
{
  gint x, y;

  if (paper == SCREENATOR_PAPER_NONE)
    return;

  cairo_save (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_set_line_width (cr, 1.0);

  if (paper == SCREENATOR_PAPER_RULED)
    {
      /* 0.25098 0.627451 1 in the ruled page. */
      cairo_set_source_rgb (cr, 0.25098, 0.627451, 1.0);
      for (y = PAPER_RULED_SPACING; y < height; y += PAPER_RULED_SPACING)
	{
	  cairo_move_to (cr, 0, y + 0.5);
	  cairo_line_to (cr, width, y + 0.5);
	}
      cairo_stroke (cr);
    }
  else if (paper == SCREENATOR_PAPER_GRAPH)
    {
      /* 0.741176 grey in the graph page. */
      cairo_set_source_rgb (cr, 0.741176, 0.741176, 0.741176);
      for (x = PAPER_GRAPH_SPACING; x < width; x += PAPER_GRAPH_SPACING)
	{
	  cairo_move_to (cr, x + 0.5, 0);
	  cairo_line_to (cr, x + 0.5, height);
	}
      for (y = PAPER_GRAPH_SPACING; y < height; y += PAPER_GRAPH_SPACING)
	{
	  cairo_move_to (cr, 0, y + 0.5);
	  cairo_line_to (cr, width, y + 0.5);
	}
      cairo_stroke (cr);
    }

  cairo_restore (cr);
}

/* Draw one full paper page.  The same function paints the background into the
 * PDF that Ctrl+S saves. */
void
draw_paper_background (cairo_t *cr, ScreenatorPaperType paper,
		       gint width, gint height)
{
  if (paper == SCREENATOR_PAPER_NONE)
    return;

  cairo_save (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgb (cr, 1.0, 1.0, 1.0);
  cairo_paint (cr);
  cairo_restore (cr);

  draw_paper_pattern (cr, paper, width, height);
}

/* The annotation window is only visible where it has content when the screen is
 * not composited, and it is transparent to input everywhere.  A paper covers
 * the whole screen, so the window has to be visible everywhere; clicks still
 * pass through to the application below, and painting mode receives them
 * through its pointer grab. */
void
update_window_shape (ScreenatorData *data)
{
  cairo_region_t *region;

  if (!data->win || !gtk_widget_get_window (data->win))
    return;

  if (data->paper != SCREENATOR_PAPER_NONE || data->composited)
    gtk_widget_shape_combine_region (data->win, NULL);
  else
    {
      region = gdk_cairo_region_create_from_surface (data->backbuffer);

      /* The text preview and its caret are drawn on the annotation window but
       * are not part of the backbuffer.  Add their pixels to the shape so they
       * are visible while the editor is open. */
      text_preview_add_shape (data, region);

      /* Active frame previews are drawn on the window as well, until they are
       * committed to the backbuffer. */
      shape_previews_add_shape (data, region);

      gtk_widget_shape_combine_region (data->win, region);
      cairo_region_destroy (region);
    }

  /* In Paper Drawing the annotation window is the active window: it takes
   * the pointer input, so clicks and scrolling do not reach the desktop or the
   * applications below.  The default input shape is the whole widget, which is
   * what a Paper window needs; in Window mode it also follows the resized
   * window instead of an outdated full-screen rectangle.  Without a paper the
   * window stays click-through. */
  if (data->paper != SCREENATOR_PAPER_NONE)
    gtk_widget_input_shape_combine_region (data->win, NULL);
  else
    {
      region = cairo_region_create ();
      gtk_widget_input_shape_combine_region (data->win, region);
      cairo_region_destroy (region);
    }
}


/* ------------------------------------------------------------------
 * Saved annotations
 *
 * The drawing layer is saved as a PNG when Screenator quits and painted back
 * into the backbuffer on the next start.  Paper Drawing pages are saved
 * separately as a PDF with Ctrl+S.
 * ------------------------------------------------------------------ */

static gchar *
annotations_path (void)
{
  return screenator_config_path ("screenator-annotations.png");
}

/* TRUE if the surface has at least one visible pixel. */
static gboolean
surface_has_annotations (cairo_surface_t *surface)
{
  gint width, height, stride, x, y;
  guchar *pixels;

  if (!surface ||
      cairo_surface_status (surface) != CAIRO_STATUS_SUCCESS ||
      cairo_image_surface_get_format (surface) != CAIRO_FORMAT_ARGB32)
    return FALSE;

  cairo_surface_flush (surface);
  width = cairo_image_surface_get_width (surface);
  height = cairo_image_surface_get_height (surface);
  stride = cairo_image_surface_get_stride (surface);
  pixels = cairo_image_surface_get_data (surface);
  if (!pixels)
    return FALSE;

  for (y = 0; y < height; y++)
    {
      guint32 *row = (guint32 *) (pixels + y * stride);

      for (x = 0; x < width; x++)
	if ((row[x] >> 24) != 0)
	  return TRUE;
    }

  return FALSE;
}

gboolean
screenator_has_annotations (cairo_surface_t *surface)
{
  return surface_has_annotations (surface);
}

/* TRUE if an image surface has any non-transparent pixel inside the given
 * rectangle.  The eraser uses this before clearing a segment so an eraser
 * stroke over empty space does not touch the vector export layer. */
gboolean
screenator_surface_has_ink_in_rect (cairo_surface_t *surface,
				    gint x, gint y,
				    gint width, gint height)
{
  cairo_format_t format;
  gint surface_width, surface_height, stride;
  gint x0, y0, x1, y1, px, py;
  guchar *pixels;

  if (!surface ||
      cairo_surface_status (surface) != CAIRO_STATUS_SUCCESS ||
      cairo_surface_get_type (surface) != CAIRO_SURFACE_TYPE_IMAGE)
    return FALSE;

  format = cairo_image_surface_get_format (surface);
  if (format != CAIRO_FORMAT_ARGB32 && format != CAIRO_FORMAT_A8)
    return FALSE;

  surface_width = cairo_image_surface_get_width (surface);
  surface_height = cairo_image_surface_get_height (surface);
  stride = cairo_image_surface_get_stride (surface);

  x0 = MAX (0, x);
  y0 = MAX (0, y);
  x1 = MIN (surface_width, x + MAX (0, width));
  y1 = MIN (surface_height, y + MAX (0, height));
  if (x1 <= x0 || y1 <= y0)
    return FALSE;

  cairo_surface_flush (surface);
  pixels = cairo_image_surface_get_data (surface);
  if (!pixels)
    return FALSE;

  for (py = y0; py < y1; py++)
    {
      if (format == CAIRO_FORMAT_A8)
	{
	  guchar *row = pixels + py * stride;

	  for (px = x0; px < x1; px++)
	    if (row[px] != 0)
	      return TRUE;
	}
      else
	{
	  guint32 *row = (guint32 *) (pixels + py * stride);

	  for (px = x0; px < x1; px++)
	    if ((row[px] >> 24) != 0)
	      return TRUE;
	}
    }

  return FALSE;
}

static void
save_annotations (ScreenatorData *data)
{
  cairo_surface_t *surface;
  gchar *path;

  /* Only the Screen Annotation layer is saved on exit.  A Paper Drawing page
   * is saved as a PDF with Ctrl+S instead. */
  surface = (data->paper != SCREENATOR_PAPER_NONE &&
	     data->screen_annotations)
    ? data->screen_annotations : data->backbuffer;

  if (!surface)
    return;

  path = annotations_path ();

  /* No drawings: remove an older file instead of saving a blank one. */
  if (!surface_has_annotations (surface))
    {
      g_unlink (path);
      g_free (path);
      return;
    }

  cairo_surface_flush (surface);
  if (cairo_surface_write_to_png (surface, path) != CAIRO_STATUS_SUCCESS)
    g_printerr ("Could not save the annotations to %s\n", path);

  g_free (path);
}

/* Paint the saved drawing layer back into the backbuffer.  Returns TRUE if
 * there was something to restore. */
static gboolean
load_annotations (ScreenatorData *data)
{
  gchar *path;
  cairo_surface_t *saved;
  cairo_t *cr;
  gboolean loaded = FALSE;
  gint width, height;

  if (!data->save_annotations_on_exit || !data->backbuffer)
    return FALSE;

  path = annotations_path ();
  saved = cairo_image_surface_create_from_png (path);
  g_free (path);

  if (cairo_surface_status (saved) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy (saved);
      return FALSE;
    }

  if (surface_has_annotations (saved))
    {
      width = cairo_image_surface_get_width (saved);
      height = cairo_image_surface_get_height (saved);

      cr = cairo_create (data->backbuffer);
      if (width > 0 && height > 0)
	cairo_scale (cr, (gdouble) data->width / width,
		     (gdouble) data->height / height);
      cairo_set_source_surface (cr, saved, 0, 0);
      cairo_paint (cr);
      cairo_destroy (cr);
      loaded = TRUE;
    }

  cairo_surface_destroy (saved);
  return loaded;
}

void remove_saved_annotations (void)
{
  gchar *path = annotations_path ();

  g_unlink (path);
  g_free (path);
}


void
screenator_mark_modified (ScreenatorData *data)
{
  data->modified = 1;

  if (data->paper != SCREENATOR_PAPER_NONE &&
      data->paper_docs[data->paper])
    {
      data->paper_docs[data->paper]->modified = TRUE;
      data->paper_page_dirty = TRUE;
      /* The active page now has ink; the continuous view can skip allocating
       * annotation surfaces for pages that never received a drawing. */
      screenator_paper_mark_ink (data, NULL);
    }
}

void clear_screen (ScreenatorData *data)
{
  if (data->paper != SCREENATOR_PAPER_NONE)
    {
      screenator_paper_clear_current (data);
      return;
    }

  /* Finish text and editable shapes before the undo snapshot so Clear Screen
   * removes pending edits along with the rest of the drawing. */
  screenator_finish_pending (data);

  /* Clearing is undoable: save the drawings before they are erased.  An
   * already empty canvas does not need an undo step. */
  if (surface_has_annotations (data->backbuffer))
    {
      snap_undo_state (data);
    }

  cairo_t *cr = cairo_create(data->backbuffer);
  cairo_set_source_rgba(cr, 0, 0, 0, 0);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint (cr);
  cairo_destroy(cr);

  GdkRectangle rect = {0, 0, data->width,
		       cairo_image_surface_get_height (data->backbuffer)};
  screenator_invalidate_rect (data, &rect);

  update_window_shape (data);

  data->painted = 0;
  if (data->paper == SCREENATOR_PAPER_NONE)
    remove_saved_annotations ();

  if(data->debug)
    g_printerr ("DEBUG: Cleared screen.\n");
}


gint reshape (gpointer user_data)
{
  ScreenatorData *data = (ScreenatorData *) user_data;

  if (data->modified && !data->composited)
    {
      if (gtk_events_pending () && data->delayed < 5)
        {
          data->delayed++ ;
        }
      else
        {
	  /* In Paper mode the window is not shaped: its shape and input
	   * region never change, so repainting the whole window on every
	   * stroke would only add scaling work and make drawing lag.  The
	   * explicit dirty rectangles already update the drawing. */
	  if (data->paper == SCREENATOR_PAPER_NONE)
	    {
	      update_window_shape (data);
	      gtk_widget_queue_draw(data->win);
	    }

          data->modified = 0;
          data->delayed = 0;
        }
    }
  return 1;
}


/* Cursor that belongs to a paint context.  The paint bucket shares the shape
 * context with the other shapes, so its type is checked separately. */
static GdkCursor *
tool_cursor_with_color (ScreenatorData *data, const gchar **xpm,
			gint hot_x, gint hot_y, const GdkRGBA *color,
			gboolean show_x)
{
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_xpm_data (xpm);
  gint width, height, channels, rowstride, x, y;
  guchar *pixels;
  GdkCursor *cursor;
  gint center_x, center_y;
  gdouble radius, rim_radius;

  if (!pixbuf)
    return NULL;

  width = gdk_pixbuf_get_width (pixbuf);
  height = gdk_pixbuf_get_height (pixbuf);
  channels = gdk_pixbuf_get_n_channels (pixbuf);
  rowstride = gdk_pixbuf_get_rowstride (pixbuf);
  pixels = gdk_pixbuf_get_pixels (pixbuf);
  if (!data->show_cursor_dot && !show_x)
    {
      cursor = gdk_cursor_new_from_pixbuf (data->display, pixbuf, hot_x, hot_y);
      g_object_unref (pixbuf);
      return cursor;
    }
  center_x = width / 2;
  center_y = height / 2;
  radius = CLAMP (data->cursor_dot_size, 1, 24) / 2.0;
  rim_radius = radius + 1.0;
  if (show_x)
    {
      radius = MAX (radius, 3.0);
      rim_radius = radius + 1.0;
    }

  /* The white rim keeps the dot or X visible on dark cursor art. */
  for (y = MAX (0, center_y - (gint) ceil (rim_radius));
       y <= MIN (height - 1, center_y + (gint) ceil (rim_radius)); y++)
    for (x = MAX (0, center_x - (gint) ceil (rim_radius));
         x <= MIN (width - 1, center_x + (gint) ceil (rim_radius)); x++)
      {
	const gint dx = x - center_x;
	const gint dy = y - center_y;
	const gdouble distance_squared = dx * dx + dy * dy;
	const gdouble diagonal_distance = fabs ((gdouble) ABS (dx) - ABS (dy));
	const gboolean x_mark = show_x && ABS (dx) <= radius &&
	  ABS (dy) <= radius && diagonal_distance < 0.5;
	const gboolean x_rim = show_x && ABS (dx) <= rim_radius &&
	  ABS (dy) <= rim_radius && diagonal_distance <= 1.5;
	const gboolean rim = show_x ? x_rim
	  : distance_squared <= rim_radius * rim_radius;
	const gboolean mark = show_x ? x_mark
	  : distance_squared <= radius * radius;
	guchar *pixel;

	if (!rim)
	  continue;
	pixel = pixels + y * rowstride + x * channels;
	pixel[0] = mark ? (show_x ? 0 :
			   (guchar) (CLAMP (color->red, 0.0, 1.0) * 255.0 + 0.5))
	               : 255;
	pixel[1] = mark ? (show_x ? 0 :
			   (guchar) (CLAMP (color->green, 0.0, 1.0) * 255.0 + 0.5))
	               : 255;
	pixel[2] = mark ? (show_x ? 0 :
			   (guchar) (CLAMP (color->blue, 0.0, 1.0) * 255.0 + 0.5))
	               : 255;
	if (channels == 4)
	  pixel[3] = 255;
      }

  cursor = gdk_cursor_new_from_pixbuf (data->display, pixbuf, hot_x, hot_y);
  g_object_unref (pixbuf);
  return cursor;
}

void
screenator_update_tool_cursors (ScreenatorData *data)
{
  GdkRGBA fill;

  if (!data || !data->display)
    return;
  fill = data->shape_fill_color;

  if (data->paint_cursor)
    g_object_unref (data->paint_cursor);
  if (data->text_cursor)
    g_object_unref (data->text_cursor);
  if (data->bucket_cursor)
    g_object_unref (data->bucket_cursor);

  data->paint_cursor = tool_cursor_with_color (
    data, paint_cursor_xpm, paint_cursor_x_hot, paint_cursor_y_hot,
    &data->pen_color, FALSE);
  data->text_cursor = tool_cursor_with_color (
    data, text_cursor_xpm, text_cursor_x_hot, text_cursor_y_hot,
    &data->pen_color, FALSE);
  data->bucket_cursor = tool_cursor_with_color (
    data, bucket_cursor_xpm, bucket_cursor_x_hot, bucket_cursor_y_hot, &fill,
    !data->shape_fill_enabled);
}

GdkCursor *get_tool_cursor (ScreenatorData *data,
			    ScreenatorPaintContext *context)
{
  if (!context)
    context = data->forced_context;

  if (context && context->type == SCREENATOR_ERASER)
    return data->erase_cursor;
  if (context && context->type == SCREENATOR_TEXT)
    return data->text_cursor;
  if (context && context->type == SCREENATOR_SHAPE &&
      data->shape_type == SCREENATOR_SHAPE_BUCKET)
    return data->bucket_cursor;

  return data->paint_cursor;
}


/* Let pointer events that would normally go to another window of this
 * application reach that window, so the floating icon, settings ring and tool
 * bar stay clickable while a drawing device is grabbed.  Events that would go
 * to another application still arrive at the full-screen drawing window, so
 * drawing over those applications is unaffected. */
gboolean screenator_paper_grab_owner_events (ScreenatorData *data)
{
  (void) data;
  return TRUE;
}

/* Point the device grab at the cursor that belongs to the given tool.  The
 * grab cursor has to be replaced by grabbing again; gdk_window_set_cursor()
 * has no effect while the device is grabbed. */
void set_device_cursor (ScreenatorData *data,
			GdkDevice *device,
			ScreenatorPaintContext *context)
{
  GdkCursor *cursor;

  if (!device || !gtk_widget_get_window (data->win))
    return;

  /* Paper modes have no global device grab: the window cursor naturally only
   * applies while the pointer is over the Paper window. */
  if (screenator_paper_local_input (data))
    {
      gdk_window_set_cursor (gtk_widget_get_window (data->win),
			     data->controls_hover > 0 ? NULL
			     : get_tool_cursor (data, context));
      return;
    }

  cursor = data->controls_hover > 0 ? NULL : get_tool_cursor (data, context);

  gdk_device_grab (device,
		   gtk_widget_get_window (data->win),
		   GDK_OWNERSHIP_NONE,
		   screenator_paper_grab_owner_events (data),
		   SCREENATOR_MOUSE_EVENTS,
		   cursor,
		   GDK_CURRENT_TIME);
}


void select_tool (ScreenatorData *data, 
		  GdkDevice *device, 
		  GdkDevice *slave_device,
		  guint state)
{
  guint buttons = 0, modifier = 0, slave_len = 0, len = 0, default_len = 0;
  guint req_buttons = 0, req_modifier = 0;
  guint i, j, success = 0;
  ScreenatorPaintContext *context = NULL;
  guchar *slave_name;
  guchar *name;
  guchar *default_name;

  /* get the data for this device */
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, device);
 
  if (device)
    {
      slave_len = strlen (gdk_device_get_name(slave_device));
      slave_name = (guchar*) g_strndup (gdk_device_get_name(slave_device), slave_len + 3);
      len = strlen (gdk_device_get_name(device));
      name = (guchar*) g_strndup (gdk_device_get_name(device), len + 3);
      default_len = strlen(DEFAULT_DEVICE_NAME);
      default_name = (guchar*) g_strndup (DEFAULT_DEVICE_NAME, default_len + 3);
      
      
      /* Extract Button/Modifiers from state (see GdkModifierType) */
      req_buttons = (state >> 8) & 31;

      req_modifier = (state >> 1) & 7;
      if (state & GDK_SHIFT_MASK) req_modifier |= 1;

      slave_name [slave_len] = 124;
      slave_name [slave_len+3] = 0;
      name [len] = 124;
      name [len+3] = 0;
      default_name [default_len] = 124;
      default_name [default_len+3] = 0;

      /*
	Iterate i up until <= req_buttons.
	For each i, find out if bits of i are _all_ in `req_buttons`.
	- If yes, lookup if there is tool and select if there is.
	- If no, try next i, no tool lookup.
      */
      context = NULL;
      if (data->forced_context)
	{
	  devdata->cur_context = data->forced_context;
	  success = 1;
	}
      i=-1;
      do
        {
	  i++;
	  if (success)
	    break;

	  /*
	    For all i > 0, find out if _all_ bits representing the iterator 'i'
	    are present in req_buttons as well. If not (none or only some are),
	    then go on.
	    The condition i==0 handles the config cases where no button is given.
	  */
	  buttons = i & req_buttons;
	  if(i > 0 && (buttons == 0 || buttons != i))
	      continue;

          j=-1;
          do
            {
              j++;
              modifier = req_modifier & ((1 << j)-1);
              slave_name [slave_len+1] = buttons + 64;
              slave_name [slave_len+2] = modifier + 48;
              name [len+1] = buttons + 64;
              name [len+2] = modifier + 48;
              default_name [default_len+1] = buttons + 64;
              default_name [default_len+2] = modifier + 48;

	            if(data->debug)
                g_printerr("DEBUG: select_tool looking up context for '%s' attached to '%s'\n", slave_name, name);

              context = g_hash_table_lookup (data->tool_config, slave_name);
              if(context) {
                  if(data->debug)
                    g_printerr("DEBUG: select_tool set context for '%s'\n", slave_name);
                  devdata->cur_context = context;
                  success = 1;
              }
              else /* try master name */
              if ((context = g_hash_table_lookup (data->tool_config, name)))
                {
                  if(data->debug)
                    g_printerr("DEBUG: select_tool set context for '%s'\n", name);
                  devdata->cur_context = context;
                  success = 1;
                }
              else /* try default_name */
                if((context = g_hash_table_lookup (data->tool_config, default_name)))
                  {
                    if(data->debug)
                      g_printerr("DEBUG: select_tool set default context '%s' for '%s'\n", default_name, name);
                    devdata->cur_context = context;
                    success = 1;
                  }
                
            }
          while (j<=3 && req_modifier >= (1u << j));
        }
      while (i < req_buttons);

      g_free (name);
      g_free (default_name);

      if (!success)
        {
          if (gdk_device_get_source(device) == GDK_SOURCE_ERASER)
            devdata->cur_context = data->default_eraser;
          else
            devdata->cur_context = data->default_pen;

	  if(data->debug)
	      g_printerr("DEBUG: select_tool set fallback context for '%s'\n", name);
        }
    }
  else
    g_printerr ("ERROR: select_tool attempted to select nonexistent device!\n");

  if(data->debug)
    g_printerr("DEBUG: select_tool setting cursor for tool type %d\n",
	       devdata->cur_context ? (gint) devdata->cur_context->type : -1);

  set_device_cursor (data, device, devdata->cur_context);

  devdata->state = state;
  devdata->lastslave = slave_device;
}



/* Page whose annotations are currently being drawn.  Used only for the
 * vector undo snapshots. */
static ScreenatorPaperPage *
paper_vector_undo_page (ScreenatorData *data)
{
  ScreenatorPaperDocument *doc;

  if (!data || data->paper == SCREENATOR_PAPER_NONE)
    return NULL;

  doc = data->paper_docs[data->paper];
  if (!doc || !doc->pages || doc->pages->len == 0)
    return NULL;

  if (doc->page >= doc->pages->len)
    doc->page = doc->pages->len - 1;

  return &g_array_index (doc->pages, ScreenatorPaperPage, doc->page);
}

/* Copy a recording surface as another recording surface.  Painting one
 * recording into another replays its operations, so the copy is a real
 * snapshot and remains vector/text. */
static cairo_surface_t *
paper_copy_vector_surface (cairo_surface_t *source)
{
  cairo_rectangle_t extents;
  cairo_surface_t *copy;
  cairo_t *cr;

  if (!source ||
      !cairo_recording_surface_get_extents (source, &extents) ||
      extents.width <= 0 || extents.height <= 0)
    return NULL;

  copy = cairo_recording_surface_create (CAIRO_CONTENT_COLOR_ALPHA, &extents);
  if (cairo_surface_status (copy) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy (copy);
      return NULL;
    }

  cr = cairo_create (copy);
  cairo_set_source_surface (cr, source, 0, 0);
  cairo_paint (cr);
  cairo_destroy (cr);

  return copy;
}

static void
paper_vector_undo_snapshot (ScreenatorData *data, gint index)
{
  ScreenatorPaperPage *page;
  cairo_surface_t *copy = NULL;
  gboolean valid = FALSE;

  if (!data || index < 0 || index >= SCREENATOR_MAX_UNDO)
    return;

  page = paper_vector_undo_page (data);
  if (page)
    {
      valid = page->vector_valid;
      if (valid && page->vector)
	copy = paper_copy_vector_surface (page->vector);
    }

  if (data->vector_undobuffer[index])
    cairo_surface_destroy (data->vector_undobuffer[index]);

  data->vector_undobuffer[index] = copy;
  data->vector_undo_valid[index] = valid;
}

/* Swap the active page's vector layer with the snapshot in one undo slot.
 * Raster undo handles what is shown on screen; this keeps the export layer in
 * step so text stays text and graphics stay vector. */
static void
paper_vector_undo_swap (ScreenatorData *data, gint index)
{
  ScreenatorPaperPage *page;
  cairo_surface_t *surface;
  gboolean valid;

  if (!data || index < 0 || index >= SCREENATOR_MAX_UNDO)
    return;

  page = paper_vector_undo_page (data);
  if (!page)
    return;

  surface = page->vector;
  valid = page->vector_valid;
  page->vector = data->vector_undobuffer[index];
  page->vector_valid = data->vector_undo_valid[index];
  data->vector_undobuffer[index] = surface;
  data->vector_undo_valid[index] = valid;
}

static void
paper_vector_undo_clear (ScreenatorData *data)
{
  gint i;

  if (!data)
    return;

  for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
    {
      if (data->page_clear_undobuffer[i])
        cairo_surface_destroy (data->page_clear_undobuffer[i]);
      data->page_clear_undobuffer[i] = NULL;
      if (data->vector_undobuffer[i])
	cairo_surface_destroy (data->vector_undobuffer[i]);
      data->vector_undobuffer[i] = NULL;
      data->vector_undo_valid[i] = FALSE;
    }
}

/* Store the page and view that belong to the snapshot in this undo slot. */
static void
paper_undo_record_position (ScreenatorData *data, gint index)
{
  ScreenatorPaperDocument *doc;
  ScreenatorPaperPage *page;
  guint page_index;

  if (!data || index < 0 || index >= SCREENATOR_MAX_UNDO)
    return;

  data->undo_paper[index] = SCREENATOR_PAPER_NONE;
  data->undo_page[index] = 0;
  data->undo_view_x[index] = 0;
  data->undo_view_y[index] = 0;
  data->undo_scroll_y[index] = 0;

  if (data->paper == SCREENATOR_PAPER_NONE)
    return;

  doc = data->paper_docs[data->paper];
  if (!doc || !doc->pages || doc->pages->len == 0)
    return;

  page_index = MIN (doc->page, doc->pages->len - 1);
  page = &g_array_index (doc->pages, ScreenatorPaperPage, page_index);

  data->undo_paper[index] = data->paper;
  data->undo_page[index] = page_index;
  data->undo_view_x[index] = page->view_x;
  data->undo_view_y[index] = page->view_y;
  data->undo_scroll_y[index] = doc->pdf_scroll_y;
}

void snap_undo_state (ScreenatorData *data)
{
  gboolean drop_oldest_drawing =
    data->undo_depth >= SCREENATOR_MAX_UNDO;

  if(data->debug)
    g_printerr ("DEBUG: Snapping undo buffer %d.\n", data->undo_head);

  if (data->page_clear_undobuffer[data->undo_head])
    cairo_surface_destroy (data->page_clear_undobuffer[data->undo_head]);
  data->page_clear_undobuffer[data->undo_head] = NULL;
  copy_surface(data->undobuffer[data->undo_head], data->backbuffer);
  paper_vector_undo_snapshot (data, data->undo_head);
  paper_undo_record_position (data, data->undo_head);

  // Increment head position
  data->undo_head++;
  if(data->undo_head >= SCREENATOR_MAX_UNDO)
    data->undo_head -= SCREENATOR_MAX_UNDO;
  data->undo_depth++;
  // See if we ran out of undo levels with oldest undo overwritten
  if(data->undo_depth > SCREENATOR_MAX_UNDO)
    data->undo_depth = SCREENATOR_MAX_UNDO;
  // Invalidate any redo from this position
  data->redo_depth = 0;
  screenator_page_redo_clear (data);
  screenator_undo_event_record (data, SCREENATOR_UNDO_EVENT_DRAWING,
			       drop_oldest_drawing);
}



void copy_surface (cairo_surface_t *dst, cairo_surface_t *src)
{
  /* Snapshotting the backbuffer for undo is on the hot path of every stroke.
   * For matching ARGB32 image surfaces a row copy is noticeably faster than
   * a Cairo paint, which otherwise takes several milliseconds at 4K. */
  if (dst && src &&
      cairo_surface_get_type (dst) == CAIRO_SURFACE_TYPE_IMAGE &&
      cairo_surface_get_type (src) == CAIRO_SURFACE_TYPE_IMAGE &&
      cairo_image_surface_get_format (dst) == CAIRO_FORMAT_ARGB32 &&
      cairo_image_surface_get_format (src) == CAIRO_FORMAT_ARGB32 &&
      cairo_image_surface_get_width (dst) == cairo_image_surface_get_width (src) &&
      cairo_image_surface_get_height (dst) == cairo_image_surface_get_height (src))
    {
      gint height = cairo_image_surface_get_height (dst);
      gint dst_stride = cairo_image_surface_get_stride (dst);
      gint src_stride = cairo_image_surface_get_stride (src);
      guchar *dst_data;
      const guchar *src_data;

      cairo_surface_flush (dst);
      cairo_surface_flush (src);
      dst_data = cairo_image_surface_get_data (dst);
      src_data = cairo_image_surface_get_data (src);

      if (dst_data && src_data)
	{
	  gint y;
	  gint row = MIN (dst_stride, src_stride);

	  for (y = 0; y < height; y++)
	    memcpy (dst_data + y * dst_stride, src_data + y * src_stride,
		    row);

	  cairo_surface_mark_dirty (dst);
	  return;
	}
    }

  {
    cairo_t *cr = cairo_create(dst);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy(cr);
  }
}



void swap_surfaces (cairo_surface_t *a, cairo_surface_t *b)
{
  int width = cairo_image_surface_get_width(a);
  int height = cairo_image_surface_get_height(a);
  cairo_surface_t *temp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  copy_surface(temp, a);
  copy_surface(a, b);
  copy_surface(b, temp);
  cairo_surface_destroy(temp);
}

/* The drawing history is document-wide within Paper mode and stays separate
 * from the Screen-mode history.  It is cleared when the active paper document
 * is replaced or reset, or when screen or paper geometry changes.  Ordinary
 * page navigation, panning, and Screen/Paper mode switches keep each mode's
 * history. */
void
reset_undo_history (ScreenatorData *data)
{
  gint i;

  screenator_undo_event_remove_type (data, SCREENATOR_UNDO_EVENT_DRAWING);
  paper_vector_undo_clear (data);
  data->undo_head = 0;
  data->undo_depth = 0;
  data->redo_depth = 0;

  for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
    {
      data->undo_paper[i] = SCREENATOR_PAPER_NONE;
      data->undo_page[i] = 0;
      data->undo_view_x[i] = 0;
      data->undo_view_y[i] = 0;
      data->undo_scroll_y[i] = 0;
    }
}

/* Remove only the requested event kind so resetting drawing snapshots does
 * not silently discard still-valid page actions, and vice versa. */
void
screenator_undo_event_remove_type (ScreenatorData *data,
				   ScreenatorUndoEvent event)
{
  GArray *stacks[2];
  guint stack_index;

  if (!data)
    return;

  stacks[0] = data->undo_events;
  stacks[1] = data->redo_events;
  for (stack_index = 0; stack_index < G_N_ELEMENTS (stacks); stack_index++)
    {
      GArray *stack = stacks[stack_index];
      gint i;

      if (!stack)
	continue;

      for (i = (gint) stack->len - 1; i >= 0; i--)
	if (g_array_index (stack, ScreenatorUndoEvent, i) == event)
	  g_array_remove_index (stack, i);
    }
}

/* Append a chronological undo event.  Any new edit invalidates the redo
 * sequence; when the drawing ring wraps, drop its oldest drawing event while
 * leaving interleaved page events in their original order. */
void
screenator_undo_event_record (ScreenatorData *data,
			      ScreenatorUndoEvent event,
			      gboolean drop_oldest_drawing)
{
  guint i;

  if (!data)
    return;

  if (!data->undo_events)
    data->undo_events = g_array_new (FALSE, FALSE,
				     sizeof (ScreenatorUndoEvent));
  if (!data->redo_events)
    data->redo_events = g_array_new (FALSE, FALSE,
				     sizeof (ScreenatorUndoEvent));
  g_array_set_size (data->redo_events, 0);

  if (drop_oldest_drawing && event == SCREENATOR_UNDO_EVENT_DRAWING)
    for (i = 0; i < data->undo_events->len; i++)
      if (g_array_index (data->undo_events, ScreenatorUndoEvent, i) ==
	  SCREENATOR_UNDO_EVENT_DRAWING)
	{
	  g_array_remove_index (data->undo_events, i);
	  break;
	}

  g_array_append_val (data->undo_events, event);
}

static void
undo_history_swap_with (ScreenatorData *data, ScreenatorUndoHistory *other)
{
  gint i;
  gboolean initialized;

  initialized = data->undo_history_initialized;
  data->undo_history_initialized = other->initialized;
  other->initialized = initialized;

#define SWAP_HISTORY_FIELD(field, type) \
  do { \
    type temporary = data->field; \
    data->field = other->field; \
    other->field = temporary; \
  } while (0)

  SWAP_HISTORY_FIELD (undo_head, gint);
  SWAP_HISTORY_FIELD (undo_depth, gint);
  SWAP_HISTORY_FIELD (redo_depth, gint);
  SWAP_HISTORY_FIELD (page_undo_stack, GArray *);
  SWAP_HISTORY_FIELD (page_redo_stack, GArray *);
  SWAP_HISTORY_FIELD (undo_events, GArray *);
  SWAP_HISTORY_FIELD (redo_events, GArray *);
  for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
    {
      SWAP_HISTORY_FIELD (undobuffer[i], cairo_surface_t *);
      SWAP_HISTORY_FIELD (page_clear_undobuffer[i], cairo_surface_t *);
      SWAP_HISTORY_FIELD (vector_undobuffer[i], cairo_surface_t *);
      SWAP_HISTORY_FIELD (vector_undo_valid[i], gboolean);
      SWAP_HISTORY_FIELD (undo_paper[i], ScreenatorPaperType);
      SWAP_HISTORY_FIELD (undo_page[i], guint);
      SWAP_HISTORY_FIELD (undo_view_x[i], gint);
      SWAP_HISTORY_FIELD (undo_view_y[i], gint);
      SWAP_HISTORY_FIELD (undo_scroll_y[i], gint);
    }

#undef SWAP_HISTORY_FIELD
}

/* Keep a drawing and page-action history for each Screen/Paper type.  The
 * active history stays in ScreenatorData and is exchanged as the visible
 * mode changes. */
void
screenator_undo_history_switch (ScreenatorData *data,
				ScreenatorPaperType target_paper)
{
  ScreenatorPaperType current_paper;
  gint i;

  if (!data || target_paper < SCREENATOR_PAPER_NONE ||
      target_paper > SCREENATOR_PAPER_PDF || data->paper == target_paper)
    return;

  current_paper = data->paper;
  /* The current slot is empty while that mode is active; save it first, then
   * restore the target mode's previously saved history. */
  undo_history_swap_with (data, &data->undo_histories[current_paper]);
  undo_history_swap_with (data, &data->undo_histories[target_paper]);

  /* A never-used mode has no ring yet.  Allocate it at the current canvas
   * size before it starts recording edits. */
  if (!data->undo_history_initialized)
    {
      for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
	data->undobuffer[i] =
	  cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
				      data->width, data->height);
      data->undo_history_initialized = TRUE;
      reset_undo_history (data);
    }
}



void undo_drawing (ScreenatorData *data)
{
  /* Swap undobuffer[head-1]->backbuffer */
  if(data->undo_depth <= 0)
    return;
  data->undo_depth--;
  data->redo_depth++;
  if(data->redo_depth > SCREENATOR_MAX_UNDO)
    data->redo_depth -= SCREENATOR_MAX_UNDO;
  data->undo_head--;
  if(data->undo_head < 0)
    data->undo_head += SCREENATOR_MAX_UNDO;

  screenator_paper_restore_undo_state (
    data, data->undo_paper[data->undo_head], data->undo_page[data->undo_head],
    data->undo_view_x[data->undo_head], data->undo_view_y[data->undo_head],
    data->undo_scroll_y[data->undo_head]);

  swap_surfaces(data->backbuffer, data->undobuffer[data->undo_head]);
  paper_vector_undo_swap (data, data->undo_head);
  screenator_paper_swap_clear (data, data->undo_head);

  /* Undoing a Clear Screen brings the drawings back; undoing something on an
   * empty canvas leaves it empty. */
  data->painted = surface_has_annotations (data->backbuffer) ? 1 : 0;

  GdkRectangle rect = {0, 0, data->width, data->height};
  screenator_invalidate_rect (data, &rect);

  screenator_mark_modified (data);

  if(data->debug)
    g_printerr ("DEBUG: Undo drawing %d.\n", data->undo_head);
}



void redo_drawing (ScreenatorData *data)
{
  if(data->redo_depth <= 0)
    return;

  screenator_paper_restore_undo_state (
    data, data->undo_paper[data->undo_head], data->undo_page[data->undo_head],
    data->undo_view_x[data->undo_head], data->undo_view_y[data->undo_head],
    data->undo_scroll_y[data->undo_head]);

  swap_surfaces(data->backbuffer, data->undobuffer[data->undo_head]);
  paper_vector_undo_swap (data, data->undo_head);
  screenator_paper_swap_clear (data, data->undo_head);

  data->redo_depth--;
  data->undo_depth++;
  data->undo_head++;
  if(data->undo_head >= SCREENATOR_MAX_UNDO)
    data->undo_head -= SCREENATOR_MAX_UNDO;

  data->painted = surface_has_annotations (data->backbuffer) ? 1 : 0;

  GdkRectangle rect = {0, 0, data->width,
		       cairo_image_surface_get_height (data->backbuffer)};
  screenator_invalidate_rect (data, &rect);

  screenator_mark_modified (data);

  if(data->debug)
    g_printerr("DEBUG: Redo drawing.\n");
}



/*
 * Translucent strokes
 *
 * Every motion event draws one short segment. Drawing those segments directly
 * onto the backbuffer with a translucent colour composites the areas where
 * segments and their round caps overlap again and again, so the stroke gets
 * darker spots at the segment joints and looks uneven.
 *
 * A translucent pen stroke is therefore collected in a layer of its own,
 * drawn there at full opacity, and composited onto the backbuffer exactly
 * once when the stroke is finished.
 */

void devdata_free (ScreenatorDeviceData *devdata)
{
  if (!devdata)
    return;

  if (devdata->stroke_ctx)
    cairo_destroy (devdata->stroke_ctx);
  if (devdata->strokebuffer)
    cairo_surface_destroy (devdata->strokebuffer);
  if (devdata->shape_points)
    g_array_free (devdata->shape_points, TRUE);
  frame_shape_clear (&devdata->frame_shape);

  g_free (devdata);
}

static gboolean
context_needs_stroke_layer (ScreenatorData *data,
			    ScreenatorPaintContext *context)
{
  return data->composited &&
	 context &&
	 context->type == SCREENATOR_PEN &&
	 context->paint_color->alpha < 1.0;
}

void stroke_begin (ScreenatorData *data, GdkDevice *dev)
{
  ScreenatorDeviceData *devdata = g_hash_table_lookup (data->devdatatable, dev);
  GdkRGBA color;

  if (!devdata || devdata->strokebuffer ||
      !context_needs_stroke_layer (data, devdata->cur_context))
    return;

  {
    gint buffer_height = data->backbuffer
      ? cairo_image_surface_get_height (data->backbuffer)
      : (gint) data->height;
    devdata->strokebuffer = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
					      data->width, buffer_height);
  }
  devdata->stroke_ctx = cairo_create (devdata->strokebuffer);
  devdata->stroke_alpha = devdata->cur_context->paint_color->alpha;

  /* The layer itself is opaque; its alpha is applied when compositing. */
  color = *devdata->cur_context->paint_color;
  color.alpha = 1.0;
  gdk_cairo_set_source_rgba (devdata->stroke_ctx, &color);
  cairo_set_operator (devdata->stroke_ctx, CAIRO_OPERATOR_OVER);
  cairo_set_antialias (devdata->stroke_ctx, CAIRO_ANTIALIAS_DEFAULT);

  devdata->stroke_bounds.width = 0;
  devdata->stroke_bounds.height = 0;
}

void stroke_finish (ScreenatorData *data, GdkDevice *dev)
{
  ScreenatorDeviceData *devdata = g_hash_table_lookup (data->devdatatable, dev);
  cairo_t *cr;

  if (!devdata || !devdata->strokebuffer)
    return;

  cr = cairo_create (data->backbuffer);
  if (devdata->stroke_bounds.width > 0 && devdata->stroke_bounds.height > 0)
    {
      cairo_rectangle (cr, devdata->stroke_bounds.x, devdata->stroke_bounds.y,
		       devdata->stroke_bounds.width, devdata->stroke_bounds.height);
      cairo_clip (cr);
    }
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_set_source_surface (cr, devdata->strokebuffer, 0, 0);
  cairo_paint_with_alpha (cr, devdata->stroke_alpha);
  cairo_destroy (cr);

  cairo_destroy (devdata->stroke_ctx);
  cairo_surface_destroy (devdata->strokebuffer);
  devdata->strokebuffer = NULL;
  devdata->stroke_ctx = NULL;

  screenator_mark_modified (data);

  if (devdata->stroke_bounds.width > 0 && devdata->stroke_bounds.height > 0)
    screenator_invalidate_rect (data, &devdata->stroke_bounds);
}

void stroke_finish_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  if (!data->devdatatable)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    stroke_finish (data, ((ScreenatorDeviceData *) value)->device);
}



void draw_line (ScreenatorData *data,
		GdkDevice *dev,
		gint x1, gint y1,
		gint x2, gint y2)
{
  GdkRectangle rect;
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);
  /* Pen strokes are smoothed with quadratic curves between the midpoints of
   * consecutive motion samples.  The eraser and the shapes keep the plain
   * line drawing. */
  gboolean smooth = devdata && devdata->cur_context &&
		    devdata->cur_context->type == SCREENATOR_PEN &&
		    (x1 != x2 || y1 != y2);
  gint minx = MIN (x1, x2);
  gint miny = MIN (y1, y2);
  gint maxx = MAX (x1, x2);
  gint maxy = MAX (y1, y2);

  if (smooth && devdata->smooth_active)
    {
      minx = MIN (minx, (gint) devdata->smooth_x);
      miny = MIN (miny, (gint) devdata->smooth_y);
      maxx = MAX (maxx, (gint) devdata->smooth_x);
      maxy = MAX (maxy, (gint) devdata->smooth_y);
    }

  rect.x = minx - data->maxwidth / 2;
  rect.y = miny - data->maxwidth / 2;
  rect.width = maxx - minx + data->maxwidth;
  rect.height = maxy - miny + data->maxwidth;

  if(data->debug)
    g_printerr("DEBUG: draw line from %d %d to %d %d\n", x1, y1, x2, y2);

  /* The continuous PDF view can show two pages at once.  The backbuffer only
   * holds the active page, so the eraser also clears each page layer the
   * stroke crosses. */
  if (devdata->cur_context &&
      devdata->cur_context->type == SCREENATOR_ERASER)
    screenator_paper_erase_line (data, x1, y1, x2, y2, data->maxwidth);

  if (devdata->cur_context->paint_ctx)
    {
      cairo_t *cr = devdata->stroke_ctx ? devdata->stroke_ctx
					: devdata->cur_context->paint_ctx;

      cairo_set_line_width(cr, data->maxwidth);
      cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
      cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
 
      if (smooth)
	{
	  gdouble midx = (x1 + x2) / 2.0;
	  gdouble midy = (y1 + y2) / 2.0;

	  if (!devdata->smooth_active)
	    {
	      devdata->smooth_x = x1;
	      devdata->smooth_y = y1;
	      devdata->smooth_active = TRUE;
	    }

	  cairo_move_to (cr, devdata->smooth_x, devdata->smooth_y);
	  cairo_curve_to (cr, x1, y1, x1, y1, midx, midy);
	  cairo_stroke (cr);

	  devdata->smooth_x = midx;
	  devdata->smooth_y = midy;
	  devdata->smooth_target_x = x2;
	  devdata->smooth_target_y = y2;
	}
      else
	{
	  cairo_move_to(cr, x1, y1);
	  cairo_line_to(cr, x2, y2);
	  cairo_stroke(cr);
	}

      if (devdata->stroke_ctx)
	{
	  /* Remember the area so it can be repainted once the layer has been
	   * composited onto the backbuffer. */
	  if (devdata->stroke_bounds.width > 0)
	    gdk_rectangle_union (&devdata->stroke_bounds, &rect,
				 &devdata->stroke_bounds);
	  else
	    devdata->stroke_bounds = rect;
	}

      screenator_mark_modified (data);
      screenator_paper_mark_ink (data, &rect);

      screenator_invalidate_rect (data, &rect);
    }

  data->painted = 1;
}


/* Finish the last half of a smoothed pen stroke.  The curve segments end at
 * the midpoint before the last sample, so draw the remaining piece as a
 * short straight line when the button is released. */
void draw_line_finish (ScreenatorData *data,
		       GdkDevice *dev)
{
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);

  if (!devdata || !devdata->smooth_active)
    return;

  devdata->smooth_active = FALSE;

  if (!devdata->cur_context || !devdata->cur_context->paint_ctx)
    return;

  {
    cairo_t *cr = devdata->stroke_ctx ? devdata->stroke_ctx
				      : devdata->cur_context->paint_ctx;
    gint x1 = (gint) devdata->smooth_x;
    gint y1 = (gint) devdata->smooth_y;
    gint x2 = (gint) devdata->smooth_target_x;
    gint y2 = (gint) devdata->smooth_target_y;
    GdkRectangle rect;

    cairo_set_line_width (cr, data->maxwidth);
    cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to (cr, x1, y1);
    cairo_line_to (cr, x2, y2);
    cairo_stroke (cr);

    rect.x = MIN (x1, x2) - data->maxwidth / 2;
    rect.y = MIN (y1, y2) - data->maxwidth / 2;
    rect.width = ABS (x1 - x2) + data->maxwidth;
    rect.height = ABS (y1 - y2) + data->maxwidth;

    if (devdata->stroke_ctx)
      {
	if (devdata->stroke_bounds.width > 0)
	  gdk_rectangle_union (&devdata->stroke_bounds, &rect,
			       &devdata->stroke_bounds);
	else
	  devdata->stroke_bounds = rect;
      }

    screenator_mark_modified (data);
    screenator_paper_mark_ink (data, &rect);
    screenator_invalidate_rect (data, &rect);
  }
}


void draw_arrow (ScreenatorData *data, 
		 GdkDevice *dev,
		 gint x1, gint y1,
		 gint width,
		 gfloat direction)
{
  GdkRectangle rect;
  GdkPoint arrowhead [4];

  /* get the data for this device */
  ScreenatorDeviceData *devdata = g_hash_table_lookup(data->devdatatable, dev);

  width = width / 2;

  /* I doubt that calculating the boundary box more exact is very useful */
  rect.x = x1 - 4 * width - 1;
  rect.y = y1 - 4 * width - 1;
  rect.width = 8 * width + 2;
  rect.height = 8 * width + 2;

  arrowhead [0].x = x1 + 4 * width * cos (direction);
  arrowhead [0].y = y1 + 4 * width * sin (direction);

  arrowhead [1].x = x1 - 3 * width * cos (direction)
                       + 3 * width * sin (direction);
  arrowhead [1].y = y1 - 3 * width * cos (direction)
                       - 3 * width * sin (direction);

  arrowhead [2].x = x1 - 2 * width * cos (direction);
  arrowhead [2].y = y1 - 2 * width * sin (direction);

  arrowhead [3].x = x1 - 3 * width * cos (direction)
                       - 3 * width * sin (direction);
  arrowhead [3].y = y1 + 3 * width * cos (direction)
                       - 3 * width * sin (direction);

  if (devdata->cur_context->paint_ctx)
    {
      cairo_set_line_width(devdata->cur_context->paint_ctx, 1);
      cairo_set_line_cap(devdata->cur_context->paint_ctx, CAIRO_LINE_CAP_ROUND);
      cairo_set_line_join(devdata->cur_context->paint_ctx, CAIRO_LINE_JOIN_ROUND);
 
      cairo_move_to(devdata->cur_context->paint_ctx, arrowhead[0].x, arrowhead[0].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[1].x, arrowhead[1].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[2].x, arrowhead[2].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[3].x, arrowhead[3].y);
      cairo_fill(devdata->cur_context->paint_ctx);

      gdk_cairo_set_source_rgba(devdata->cur_context->paint_ctx, data->black);

      cairo_move_to(devdata->cur_context->paint_ctx, arrowhead[0].x, arrowhead[0].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[1].x, arrowhead[1].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[2].x, arrowhead[2].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[3].x, arrowhead[3].y);
      cairo_line_to(devdata->cur_context->paint_ctx, arrowhead[0].x, arrowhead[0].y);
      cairo_stroke(devdata->cur_context->paint_ctx);

      gdk_cairo_set_source_rgba(devdata->cur_context->paint_ctx, devdata->cur_context->paint_color);
    
      screenator_mark_modified (data);
      screenator_paper_mark_ink (data, &rect);

      screenator_invalidate_rect (data, &rect);
    }

  data->painted = 1;
}




/* The line and the arrow share the same drawing code; the arrow additionally
 * gets a head at the end point. */
static gboolean
shape_is_line (ScreenatorShapeType type)
{
  return type == SCREENATOR_SHAPE_LINE ||
	 type == SCREENATOR_SHAPE_ARROW;
}


static gboolean
shape_has_arrow (ScreenatorShapeType type)
{
  return type == SCREENATOR_SHAPE_ARROW;
}


/* Arrow proportions, relative to w = pen width * 0.5 + ARROW_HEAD_EXTRA_WIDTH.
 * The extra width keeps a thin line's head easy to see, while the head still
 * grows with the line thickness. */
#define ARROW_HEAD_LENGTH 6.3
#define ARROW_HEAD_HALF_WIDTH 2.3
#define ARROW_HEAD_EXTRA_WIDTH 2.0

/* Draw an arrow as one filled polygon that contains the shaft and the
 * requested heads.  The head is a plain triangle: the shaft joins the middle
 * of its base, with no notch.  Building it as a single path keeps translucent
 * strokes at one opacity, avoids seams between shaft and heads, and leaves the
 * tips as sharp corners. */
static void
shape_draw_arrow_heads (cairo_t *cr, gint line_width,
			gint x0, gint y0, gint x1, gint y1,
			ScreenatorArrowHeads heads,
			const GdkRGBA *color)
{
  gdouble dx = x1 - x0;
  gdouble dy = y1 - y0;
  gdouble length = hypot (dx, dy);
  gdouble ca, sa, px, py;
  gdouble w, head_len, barb, half;
  gdouble base0, base1;
  gboolean start_head, end_head;

  if (length < 1.0)
    return;

  if (heads == SCREENATOR_ARROW_HEADS_NONE)
    {
      gdk_cairo_set_source_rgba (cr, color);
      cairo_set_line_width (cr, MAX (1, line_width));
      cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
      cairo_move_to (cr, x0, y0);
      cairo_line_to (cr, x1, y1);
      cairo_stroke (cr);
      return;
    }

  start_head = heads == SCREENATOR_ARROW_HEADS_START ||
	       heads == SCREENATOR_ARROW_HEADS_BOTH;
  end_head = heads == SCREENATOR_ARROW_HEADS_END ||
	     heads == SCREENATOR_ARROW_HEADS_BOTH;

  ca = dx / length;
  sa = dy / length;
  /* Unit perpendicular to the arrow: (sa, -ca). */
  px = sa;
  py = -ca;

  w = MAX (1, line_width) * 0.5 + ARROW_HEAD_EXTRA_WIDTH;
  head_len = ARROW_HEAD_LENGTH * w;
  barb = ARROW_HEAD_HALF_WIDTH * w;
  half = line_width / 2.0;

  /* Keep the heads from crossing each other on a short arrow. */
  if (start_head && end_head)
    head_len = MIN (head_len, length * 0.45);
  else
    head_len = MIN (head_len, length * 0.9);

  base0 = start_head ? head_len : 0.0;
  base1 = length - (end_head ? head_len : 0.0);

  cairo_save (cr);
  cairo_new_path (cr);

  /* Start side: either a head tip or a flat tail. */
  if (start_head)
    {
      cairo_move_to (cr, x0, y0);
      cairo_line_to (cr, x0 + base0 * ca + barb * px,
		     y0 + base0 * sa + barb * py);
      cairo_line_to (cr, x0 + base0 * ca + half * px,
		     y0 + base0 * sa + half * py);
    }
  else
    cairo_move_to (cr, x0 + half * px, y0 + half * py);

  /* Shaft, one side. */
  cairo_line_to (cr, x0 + base1 * ca + half * px,
		 y0 + base1 * sa + half * py);

  /* End side: either a head tip or a flat tail. */
  if (end_head)
    {
      cairo_line_to (cr, x0 + base1 * ca + barb * px,
		     y0 + base1 * sa + barb * py);
      cairo_line_to (cr, x1, y1);
      cairo_line_to (cr, x0 + base1 * ca - barb * px,
		     y0 + base1 * sa - barb * py);
    }
  else
    cairo_line_to (cr, x1 + half * px, y1 + half * py);

  cairo_line_to (cr, x0 + base1 * ca - half * px,
		 y0 + base1 * sa - half * py);

  /* Shaft, other side, back to the start. */
  cairo_line_to (cr, x0 + base0 * ca - half * px,
		 y0 + base0 * sa - half * py);

  if (start_head)
    {
      cairo_line_to (cr, x0 + base0 * ca - barb * px,
		     y0 + base0 * sa - barb * py);
      cairo_close_path (cr);
    }
  else
    {
      cairo_line_to (cr, x0 - half * px, y0 - half * py);
      cairo_close_path (cr);
    }

  gdk_cairo_set_source_rgba (cr, color);
  cairo_fill (cr);
  cairo_restore (cr);
}

/* Build an ellipse path centred on (cx, cy). */
static void
ellipse_build_path (cairo_t *cr, gdouble cx, gdouble cy,
		    gdouble rx, gdouble ry)
{
  cairo_save (cr);
  cairo_translate (cr, cx, cy);
  cairo_scale (cr, rx, ry);
  cairo_arc (cr, 0, 0, 1, 0, 2 * G_PI);
  cairo_restore (cr);
}

/* Stroke an ellipse but keep only the part outside its border.  Clipping the
 * centred stroke to the region outside the original path gives an exact
 * outside stroke for thin and thick pens alike. */
static void
ellipse_stroke_outside (cairo_t *cr, gdouble cx, gdouble cy,
			gdouble rx, gdouble ry, gint line_width)
{
  gdouble pad = line_width + 8.0;

  cairo_save (cr);
  cairo_new_path (cr);
  cairo_rectangle (cr, cx - rx - pad, cy - ry - pad,
		   2.0 * (rx + pad), 2.0 * (ry + pad));
  ellipse_build_path (cr, cx, cy, rx, ry);
  cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
  cairo_clip (cr);
  cairo_new_path (cr);
  ellipse_build_path (cr, cx, cy, rx, ry);
  /* The clip discards the inside half of Cairo's centred stroke.  Double
   * the stroke so the visible outside half matches the selected pen width. */
  cairo_set_line_width (cr, 2.0 * line_width);
  cairo_stroke (cr);
  cairo_restore (cr);
}

/* Draw a shape with the current pen width, colour and opacity on the given
 * cairo context.  Used both for the live preview and for committing the
 * shape to the backbuffer. */
void
draw_shape (ScreenatorData *data, cairo_t *cr, ScreenatorShapeType type,
	    gint x0, gint y0, gint x1, gint y1)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);
  gint x, y, w, h;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (shape_is_line (type))
    {
      if (x0 == x1 && y0 == y1)
	return;

      if (shape_has_arrow (type))
	{
	  shape_draw_arrow_heads (cr, line_width, x0, y0, x1, y1,
				  SCREENATOR_ARROW_HEADS_END, &color);
	  return;
	}

      cairo_move_to (cr, x0, y0);
      cairo_line_to (cr, x1, y1);
      cairo_stroke (cr);
      return;
    }

  x = MIN (x0, x1);
  y = MIN (y0, y1);
  w = ABS (x1 - x0);
  h = ABS (y1 - y0);

  /* The rounded rectangle has a corner radius the user can adjust after the
   * drag, so it is drawn by its own function. */
  if (type == SCREENATOR_SHAPE_ROUNDED_RECTANGLE)
    {
      draw_rounded_rect (data, cr, x0, y0, x1, y1, MIN (w, h) / 4.0);
      return;
    }

  if (type == SCREENATOR_SHAPE_ELLIPSE)
    {
      gdouble rx = w / 2.0;
      gdouble ry = h / 2.0;

      if (w < 1 || h < 1)
	return;

      if (data->shape_fill_enabled)
	{
	  GdkRGBA fill = data->shape_fill_color;

	  ellipse_build_path (cr, x + rx, y + ry, rx, ry);

	  fill.alpha = data->opacity;
	  gdk_cairo_set_source_rgba (cr, &fill);
	  cairo_fill (cr);
	  gdk_cairo_set_source_rgba (cr, &color);
	}

      ellipse_stroke_outside (cr, x + rx, y + ry, rx, ry, line_width);
      return;
    }

  return;
}


/* Bounding box of a shape, padded for the stroke width and, for arrows, for
 * the head at the end point. */
/* Draw an editable line or arrow with its selected heads. */
void
draw_line_shape (ScreenatorData *data, cairo_t *cr,
		 const ScreenatorLine *line)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);

  color.alpha = data->opacity;

  if (line->type == SCREENATOR_SHAPE_ARROW)
    shape_draw_arrow_heads (cr, line_width, line->x0, line->y0,
			    line->x1, line->y1, line->heads, &color);
  else
    draw_shape (data, cr, SCREENATOR_SHAPE_LINE,
		line->x0, line->y0, line->x1, line->y1);
}

void
shape_get_bounds (ScreenatorData *data, ScreenatorShapeType type,
		  gint x0, gint y0, gint x1, gint y1,
		  GdkRectangle *bounds)
{
  gint pad = (gint) data->pen_width * 2 + 4;

  bounds->x = MIN (x0, x1) - pad;
  bounds->y = MIN (y0, y1) - pad;
  bounds->width = ABS (x1 - x0) + 2 * pad;
  bounds->height = ABS (y1 - y0) + 2 * pad;
}

/* Bounding box of an editable line or arrow, padded for the stroke, the arrow
 * head and the two end handles. */
void
line_get_bounds (ScreenatorData *data, const ScreenatorLine *line,
		 GdkRectangle *bounds)
{
  gint pad = MAX ((gint) data->pen_width * 6 + 16,
		  (gint) LINE_HEADS_HANDLE_OFFSET + 20);

  shape_get_bounds (data, line->type, line->x0, line->y0,
		    line->x1, line->y1, bounds);

  bounds->x -= pad;
  bounds->y -= pad;
  bounds->width += 2 * pad;
  bounds->height += 2 * pad;
}

/* Commit one editable line or arrow to the backbuffer.  A click without a drag
 * leaves nothing behind. */
void
line_finish (ScreenatorData *data, ScreenatorDeviceData *devdata)
{
  GdkRectangle bounds;
  gboolean drawable;

  if (!devdata || !devdata->line_active)
    return;

  line_get_bounds (data, &devdata->line, &bounds);

  drawable = devdata->line.x0 != devdata->line.x1 ||
	     devdata->line.y0 != devdata->line.y1;

  devdata->line_active = FALSE;
  devdata->line_drag = SCREENATOR_LINE_HANDLE_NONE;

  if (drawable)
    {
      cairo_t *cr;

      snap_undo_state (data);
      cr = cairo_create (data->backbuffer);
      draw_line_shape (data, cr, &devdata->line);
      cairo_destroy (cr);
      paper_record_line_shape (data, &devdata->line);

      screenator_mark_modified (data);
      data->painted = 1;
    }

  if (data->win && bounds.width > 0 && bounds.height > 0)
    {
      screenator_paper_mark_ink (data, &bounds);
      screenator_invalidate_rect (data, &bounds);
    }
}

/* Commit every editable line and arrow, e.g. when painting mode ends or
 * another tool is chosen. */
void
line_finish_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  if (!data->devdatatable)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    line_finish (data, value);
}


/* Build the rounded-rectangle path.  A radius of zero gives a sharp
 * rectangle; the radius is clamped to half the shorter side, where the shape
 * becomes a stadium. */
static void
rounded_rect_path (cairo_t *cr, gdouble x0, gdouble y0, gdouble x1, gdouble y1,
		   gdouble radius)
{
  gdouble x = MIN (x0, x1);
  gdouble y = MIN (y0, y1);
  gdouble w = ABS (x1 - x0);
  gdouble h = ABS (y1 - y0);
  gdouble max_radius = MIN (w, h) / 2.0;

  radius = CLAMP (radius, 0.0, max_radius);

  if (radius < 0.5)
    {
      cairo_rectangle (cr, x, y, w, h);
      return;
    }

  cairo_new_sub_path (cr);
  cairo_arc (cr, x + w - radius, y + radius, radius, -G_PI_2, 0);
  cairo_arc (cr, x + w - radius, y + h - radius, radius, 0, G_PI_2);
  cairo_arc (cr, x + radius, y + h - radius, radius, G_PI_2, G_PI);
  cairo_arc (cr, x + radius, y + radius, radius, G_PI, 3 * G_PI_2);
  cairo_close_path (cr);
}


/* Stroke a rounded rectangle with only the outside half of the stroke. */
static void
rounded_rect_stroke_outside (cairo_t *cr, gdouble x0, gdouble y0,
			     gdouble x1, gdouble y1, gdouble radius,
			     gint line_width)
{
  gdouble pad = line_width + 8.0;
  gdouble x = MIN (x0, x1);
  gdouble y = MIN (y0, y1);
  gdouble w = ABS (x1 - x0);
  gdouble h = ABS (y1 - y0);

  cairo_save (cr);
  cairo_new_path (cr);
  cairo_rectangle (cr, x - pad, y - pad, w + 2.0 * pad, h + 2.0 * pad);
  rounded_rect_path (cr, x0, y0, x1, y1, radius);
  cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
  cairo_clip (cr);
  cairo_new_path (cr);
  rounded_rect_path (cr, x0, y0, x1, y1, radius);
  /* Only the outside half survives the clip. */
  cairo_set_line_width (cr, 2.0 * line_width);
  cairo_stroke (cr);
  cairo_restore (cr);
}


/* Draw a rounded rectangle with an explicit corner radius.  Used for the
 * editable shape whose roundness handle changes the radius. */
void
draw_rounded_rect (ScreenatorData *data, cairo_t *cr,
		   gint x0, gint y0, gint x1, gint y1, gdouble radius)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);
  gint w = ABS (x1 - x0);
  gint h = ABS (y1 - y0);

  if (w < 1 || h < 1)
    return;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (data->shape_fill_enabled)
    {
      GdkRGBA fill = data->shape_fill_color;

      rounded_rect_path (cr, x0, y0, x1, y1, radius);

      fill.alpha = data->opacity;
      gdk_cairo_set_source_rgba (cr, &fill);
      cairo_fill (cr);
      gdk_cairo_set_source_rgba (cr, &color);
    }

  rounded_rect_stroke_outside (cr, x0, y0, x1, y1, radius, line_width);
}


/* --- Editable frame shapes ------------------------------------------------
 *
 * The rectangle, ellipse, rounded rectangle, text, math plot and parallel
 * lines all share one frame: a centre, a width, a height and a rotation.  A
 * placed shape stays editable until it is committed, so it can still be
 * moved, resized and rotated with its handles.
 */

/* Distance between the top edge and the rotation handle. */
#define FRAME_HANDLE_OFFSET 32.0
#define FRAME_HANDLE_MARGIN 64

/* Release the strings owned by a frame shape and reset it. */
void
frame_shape_clear (ScreenatorFrameShape *shape)
{
  if (!shape)
    return;

  g_free (shape->expression);
  g_free (shape->text);
  g_free (shape->font);
  memset (shape, 0, sizeof (*shape));
}

/* Local (unrotated) frame coordinates to screen coordinates. */
void
frame_local_to_screen (const ScreenatorFrame *frame, gdouble lx, gdouble ly,
		       gdouble *x, gdouble *y)
{
  gdouble c = cos (frame->rotation);
  gdouble s = sin (frame->rotation);

  *x = frame->cx + lx * c - ly * s;
  *y = frame->cy + lx * s + ly * c;
}

/* Screen coordinates to local frame coordinates. */
void
frame_screen_to_local (const ScreenatorFrame *frame, gdouble x, gdouble y,
		       gdouble *lx, gdouble *ly)
{
  gdouble c = cos (frame->rotation);
  gdouble s = sin (frame->rotation);
  gdouble dx = x - frame->cx;
  gdouble dy = y - frame->cy;

  *lx = dx * c + dy * s;
  *ly = -dx * s + dy * c;
}

/* Font size of a Pango description in pixels, so text can be scaled by the
 * size handle.  Pango reports point sizes unless they are marked absolute. */
gdouble
frame_font_pixel_size (const gchar *font)
{
  PangoFontDescription *desc =
    pango_font_description_from_string (font ? font : KEY_DFLT_FONT);
  gdouble size;

  if (pango_font_description_get_size_is_absolute (desc))
    size = pango_font_description_get_size (desc) / (gdouble) PANGO_SCALE;
  else
    size = pango_font_description_get_size (desc) / (gdouble) PANGO_SCALE *
      96.0 / 72.0;

  pango_font_description_free (desc);

  return MAX (size, 1.0);
}

/* Keep Arial Bold available as the final family for glyphs missing from the
 * selected font.  Pango applies the description's weight to every family in
 * its family list. */
PangoFontDescription *
screenator_font_description_new (const gchar *font)
{
  PangoFontDescription *desc =
    pango_font_description_from_string (font ? font : KEY_DFLT_FONT);
  const gchar *family = pango_font_description_get_family (desc);
  gboolean has_arial = FALSE;

  if (family && *family)
    {
      gchar **families = g_strsplit (family, ",", -1);
      guint i;

      for (i = 0; families[i]; i++)
	{
	  gchar *name = g_strstrip (families[i]);
	  if (g_ascii_strcasecmp (name, "Arial") == 0)
	    {
	      has_arial = TRUE;
	      break;
	    }
	}

      if (!has_arial)
	{
	  gchar *family_list = g_strdup_printf ("%s, Arial", family);
	  pango_font_description_set_family (desc, family_list);
	  g_free (family_list);
	}

      g_strfreev (families);
    }

  return desc;
}

/* Build the Pango layout of a text frame at its current font size. */
static PangoLayout *
frame_text_layout (cairo_t *cr, const ScreenatorFrameShape *shape)
{
  PangoLayout *layout = pango_cairo_create_layout (cr);
  PangoFontDescription *desc =
    screenator_font_description_new (shape->font);

  if (shape->font_size > 0.0)
    pango_font_description_set_absolute_size (desc,
					      shape->font_size * PANGO_SCALE);

  pango_layout_set_text (layout, shape->text ? shape->text : "", -1);
  pango_layout_set_font_description (layout, desc);
  pango_font_description_free (desc);

  return layout;
}

/* Measure a text frame and update its width and height.  The ink extents are
 * used so the frame hugs the glyphs; the ink offset is applied when the text
 * is drawn. */
void
frame_shape_measure_text (ScreenatorFrameShape *shape)
{
  cairo_surface_t *surface;
  cairo_t *cr;
  PangoLayout *layout;
  PangoRectangle ink;

  if (!shape || shape->type != SCREENATOR_SHAPE_TEXT)
    return;

  surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, 1, 1);
  cr = cairo_create (surface);
  layout = frame_text_layout (cr, shape);
  pango_layout_get_pixel_extents (layout, &ink, NULL);

  shape->frame.w = MAX (ink.width, 1);
  shape->frame.h = MAX (ink.height, 1);
  shape->text_off_x = ink.x;
  shape->text_off_y = ink.y;

  g_object_unref (layout);
  cairo_destroy (cr);
  cairo_surface_destroy (surface);
}

/* Position of a frame handle in screen coordinates. */
void
frame_handle_position (const ScreenatorFrameShape *shape,
		       ScreenatorFrameHandle handle, GdkPoint *pos)
{
  const ScreenatorFrame *frame = &shape->frame;
  gdouble lx = 0.0;
  gdouble ly = 0.0;
  gdouble x, y;

  switch (handle)
    {
    case SCREENATOR_FRAME_HANDLE_SIZE_TL:
      lx = -frame->w / 2.0;
      ly = -frame->h / 2.0;
      break;
    case SCREENATOR_FRAME_HANDLE_SIZE_TR:
      lx = frame->w / 2.0;
      ly = -frame->h / 2.0;
      break;
    case SCREENATOR_FRAME_HANDLE_SIZE_BL:
      lx = -frame->w / 2.0;
      ly = frame->h / 2.0;
      break;
    case SCREENATOR_FRAME_HANDLE_SIZE_BR:
      lx = frame->w / 2.0;
      ly = frame->h / 2.0;
      break;
    case SCREENATOR_FRAME_HANDLE_ROTATE:
      ly = -(frame->h / 2.0 + FRAME_HANDLE_OFFSET);
      break;
    case SCREENATOR_FRAME_HANDLE_EXTRA:
      if (shape->type == SCREENATOR_SHAPE_ROUNDED_RECTANGLE)
	{
	  lx = -frame->w / 2.0 +
	    CLAMP (shape->extra, 0.0, MIN (frame->w, frame->h) / 2.0);
	  ly = -frame->h / 2.0;
	}
      else if (shape->type == SCREENATOR_SHAPE_BARS ||
	       shape->type == SCREENATOR_SHAPE_RANDOM)
	lx = -(frame->w / 2.0 + FRAME_HANDLE_OFFSET);
      break;
    case SCREENATOR_FRAME_HANDLE_ARROWS:
      if (shape->type == SCREENATOR_SHAPE_BARS)
	lx = frame->w / 2.0 + FRAME_HANDLE_OFFSET;
      break;
    default:
      break;
    }

  frame_local_to_screen (frame, lx, ly, &x, &y);
  pos->x = (gint) round (x);
  pos->y = (gint) round (y);
}

/* --- Math expression parser ----------------------------------------------
 *
 * The Math tool takes a small expression, e.g. "cos(2*pi*x)" in rectangular
 * mode or "cos(3*theta)" in polar mode.  The parser below understands
 * numbers, the variables x and theta, the constants pi and e, the operators
 * + - * / ^, parentheses and a set of common functions.  Multiplication can
 * be written explicitly or implied ("2*pi*x", "2pi" or "2(x+1)").
 */

#ifndef M_E
#define M_E 2.7182818284590452354
#endif

typedef enum
{
  MATH_NODE_NUMBER,
  MATH_NODE_VARIABLE,   /* x, the rectangular plot's input */
  MATH_NODE_THETA,      /* theta, the polar plot's angle */
  MATH_NODE_ADD,
  MATH_NODE_SUB,
  MATH_NODE_MUL,
  MATH_NODE_DIV,
  MATH_NODE_POW,
  MATH_NODE_NEG,
  MATH_NODE_FUNCTION
} MathNodeType;

typedef struct MathNode
{
  MathNodeType     type;
  gdouble          number;
  gint             function;
  struct MathNode *left;
  struct MathNode *right;
} MathNode;

typedef struct
{
  const gchar *name;
  gdouble    (*fn) (gdouble);
} MathFunctionDef;

/* The unit step is 0 for negative values and 1 from zero upwards.  The Dirac
 * delta is zero everywhere in ordinary sampling; the plot code finds where
 * its argument vanishes and draws the spike as an arrow. */
static gdouble
math_unit (gdouble value)
{
  return value < 0.0 ? 0.0 : 1.0;
}

static gdouble
math_delta (gdouble value)
{
  (void) value;
  return 0.0;
}

/* Rectangle pulse: one for |value| <= 1/2 and zero elsewhere. */
static gdouble
math_rect (gdouble value)
{
  return (value >= -0.5 && value <= 0.5) ? 1.0 : 0.0;
}

static const MathFunctionDef math_functions[] =
{
  { "sin", sin }, { "cos", cos }, { "tan", tan },
  { "asin", asin }, { "acos", acos }, { "atan", atan },
  { "sinh", sinh }, { "cosh", cosh }, { "tanh", tanh },
  { "sqrt", sqrt }, { "abs", fabs }, { "exp", exp },
  { "log", log }, { "ln", log }, { "log10", log10 },
  { "floor", floor }, { "ceil", ceil },
  { "unit", math_unit }, { "delta", math_delta },
  { "rect", math_rect }
};

typedef struct
{
  const gchar *text;
  const gchar *pos;
  gchar       *error;
} MathParser;

static MathNode *math_parse_expression (MathParser *parser);
static MathNode *math_parse_unary (MathParser *parser);

static MathNode *
math_node_new (MathNodeType type, MathNode *left, MathNode *right)
{
  MathNode *node = g_new0 (MathNode, 1);

  node->type = type;
  node->left = left;
  node->right = right;

  return node;
}

static void
math_node_free (MathNode *node)
{
  if (!node)
    return;

  math_node_free (node->left);
  math_node_free (node->right);
  g_free (node);
}

static void
math_parser_error (MathParser *parser, const gchar *format, ...)
{
  va_list args;

  if (parser->error)
    return;

  va_start (args, format);
  parser->error = g_strdup_vprintf (format, args);
  va_end (args);
}

static void
math_skip_space (MathParser *parser)
{
  while (g_ascii_isspace (*parser->pos))
    parser->pos++;
}

static gboolean
math_starts_primary (gchar c)
{
  return g_ascii_isdigit (c) || c == '.' || c == '(' ||
	 g_ascii_isalpha (c) || c == '_';
}

static MathNode *
math_parse_primary (MathParser *parser)
{
  MathNode *node;

  math_skip_space (parser);

  if (*parser->pos == '(')
    {
      parser->pos++;
      node = math_parse_expression (parser);
      math_skip_space (parser);

      if (*parser->pos != ')')
	{
	  math_parser_error (parser, "Expected ')'.");
	  math_node_free (node);
	  return NULL;
	}
      parser->pos++;
      return node;
    }

  if (g_ascii_isdigit (*parser->pos) || *parser->pos == '.')
    {
      gchar *end;

      node = math_node_new (MATH_NODE_NUMBER, NULL, NULL);
      node->number = g_ascii_strtod (parser->pos, &end);

      if (end == parser->pos)
	{
	  math_parser_error (parser, "Invalid number.");
	  math_node_free (node);
	  return NULL;
	}

      parser->pos = end;
      return node;
    }

  if (g_ascii_isalpha (*parser->pos) || *parser->pos == '_')
    {
      const gchar *start = parser->pos;
      gchar *name;
      guint i;

      while (g_ascii_isalnum (*parser->pos) || *parser->pos == '_')
	parser->pos++;

      name = g_ascii_strdown (start, parser->pos - start);

      if (strcmp (name, "x") == 0)
	{
	  g_free (name);
	  return math_node_new (MATH_NODE_VARIABLE, NULL, NULL);
	}
      if (strcmp (name, "theta") == 0)
	{
	  g_free (name);
	  return math_node_new (MATH_NODE_THETA, NULL, NULL);
	}
      if (strcmp (name, "pi") == 0)
	{
	  g_free (name);
	  node = math_node_new (MATH_NODE_NUMBER, NULL, NULL);
	  node->number = G_PI;
	  return node;
	}
      if (strcmp (name, "e") == 0)
	{
	  g_free (name);
	  node = math_node_new (MATH_NODE_NUMBER, NULL, NULL);
	  node->number = M_E;
	  return node;
	}

      for (i = 0; i < G_N_ELEMENTS (math_functions); i++)
	if (strcmp (name, math_functions[i].name) == 0)
	  break;

      if (i == G_N_ELEMENTS (math_functions))
	{
	  math_parser_error (parser, "Unknown name \"%s\".", name);
	  g_free (name);
	  return NULL;
	}

      g_free (name);

      math_skip_space (parser);
      if (*parser->pos != '(')
	{
	  math_parser_error (parser, "Expected '(' after %s.",
			     math_functions[i].name);
	  return NULL;
	}
      parser->pos++;

      node = math_parse_expression (parser);
      math_skip_space (parser);

      if (*parser->pos != ')')
	{
	  math_parser_error (parser, "Expected ')'.");
	  math_node_free (node);
	  return NULL;
	}
      parser->pos++;

      {
	MathNode *call = math_node_new (MATH_NODE_FUNCTION, node, NULL);

	call->function = i;
	return call;
      }
    }

  if (*parser->pos == '\0')
    math_parser_error (parser, "The expression is incomplete.");
  else
    math_parser_error (parser, "Unexpected \"%c\".", *parser->pos);

  return NULL;
}

static MathNode *
math_parse_power (MathParser *parser)
{
  MathNode *left = math_parse_primary (parser);
  MathNode *right;

  if (!left)
    return NULL;

  math_skip_space (parser);
  if (*parser->pos != '^')
    return left;

  parser->pos++;
  right = math_parse_unary (parser);
  if (!right)
    {
      math_node_free (left);
      return NULL;
    }

  return math_node_new (MATH_NODE_POW, left, right);
}

static MathNode *
math_parse_unary (MathParser *parser)
{
  MathNode *node;

  math_skip_space (parser);

  if (*parser->pos == '+')
    {
      parser->pos++;
      return math_parse_unary (parser);
    }
  if (*parser->pos == '-')
    {
      parser->pos++;
      node = math_parse_unary (parser);
      if (!node)
	return NULL;
      return math_node_new (MATH_NODE_NEG, node, NULL);
    }

  return math_parse_power (parser);
}

static MathNode *
math_parse_term (MathParser *parser)
{
  MathNode *left = math_parse_unary (parser);
  MathNode *right;

  if (!left)
    return NULL;

  for (;;)
    {
      math_skip_space (parser);

      if (*parser->pos == '*')
	{
	  parser->pos++;
	  right = math_parse_unary (parser);
	  if (!right)
	    {
	      math_node_free (left);
	      return NULL;
	    }
	  left = math_node_new (MATH_NODE_MUL, left, right);
	}
      else if (*parser->pos == '/')
	{
	  parser->pos++;
	  right = math_parse_unary (parser);
	  if (!right)
	    {
	      math_node_free (left);
	      return NULL;
	    }
	  left = math_node_new (MATH_NODE_DIV, left, right);
	}
      else if (math_starts_primary (*parser->pos))
	{
	  /* Implied multiplication: 2pi, 2(x+1), x sin(x). */
	  right = math_parse_unary (parser);
	  if (!right)
	    {
	      math_node_free (left);
	      return NULL;
	    }
	  left = math_node_new (MATH_NODE_MUL, left, right);
	}
      else
	break;
    }

  return left;
}

static MathNode *
math_parse_expression (MathParser *parser)
{
  MathNode *left = math_parse_term (parser);
  MathNode *right;

  if (!left)
    return NULL;

  for (;;)
    {
      math_skip_space (parser);

      if (*parser->pos == '+')
	{
	  parser->pos++;
	  right = math_parse_term (parser);
	  if (!right)
	    {
	      math_node_free (left);
	      return NULL;
	    }
	  left = math_node_new (MATH_NODE_ADD, left, right);
	}
      else if (*parser->pos == '-')
	{
	  parser->pos++;
	  right = math_parse_term (parser);
	  if (!right)
	    {
	      math_node_free (left);
	      return NULL;
	    }
	  left = math_node_new (MATH_NODE_SUB, left, right);
	}
      else
	break;
    }

  return left;
}

/* Parse an expression into a tree.  On failure NULL is returned and, when
 * "error" is not NULL, it receives a newly allocated message. */
static MathNode *
math_parse (const gchar *expression, gchar **error)
{
  MathParser parser;
  MathNode *root;

  if (error)
    *error = NULL;

  if (!expression || !*expression)
    {
      if (error)
	*error = g_strdup ("Enter a function of x.");
      return NULL;
    }

  parser.text = expression;
  parser.pos = expression;
  parser.error = NULL;

  root = math_parse_expression (&parser);

  if (root && !parser.error)
    {
      math_skip_space (&parser);
      if (*parser.pos != '\0')
	math_parser_error (&parser, "Unexpected \"%c\".", *parser.pos);
    }

  if (parser.error)
    {
      math_node_free (root);
      root = NULL;
      if (error)
	*error = parser.error;
      else
	g_free (parser.error);
    }

  return root;
}

/* Check an expression for the Math Function dialog. */
gboolean
math_expression_is_valid (const gchar *expression, gchar **error)
{
  MathNode *root = math_parse (expression, error);

  if (!root)
    return FALSE;

  math_node_free (root);
  return TRUE;
}

static gdouble
math_node_eval (const MathNode *node, gdouble x, gdouble theta)
{
  switch (node->type)
    {
    case MATH_NODE_NUMBER:
      return node->number;
    case MATH_NODE_VARIABLE:
      return x;
    case MATH_NODE_THETA:
      return theta;
    case MATH_NODE_ADD:
      return math_node_eval (node->left, x, theta) +
	math_node_eval (node->right, x, theta);
    case MATH_NODE_SUB:
      return math_node_eval (node->left, x, theta) -
	math_node_eval (node->right, x, theta);
    case MATH_NODE_MUL:
      return math_node_eval (node->left, x, theta) *
	math_node_eval (node->right, x, theta);
    case MATH_NODE_DIV:
      return math_node_eval (node->left, x, theta) /
	math_node_eval (node->right, x, theta);
    case MATH_NODE_POW:
      return pow (math_node_eval (node->left, x, theta),
		  math_node_eval (node->right, x, theta));
    case MATH_NODE_NEG:
      return -math_node_eval (node->left, x, theta);
    case MATH_NODE_FUNCTION:
      return math_functions[node->function].fn (
	math_node_eval (node->left, x, theta));
    }

  return NAN;
}

/* Evaluate the expression for one sample of the active variable. */
static gdouble
math_eval_variable (const MathNode *root, gdouble value, gboolean polar)
{
  return polar ? math_node_eval (root, 0.0, value)
	       : math_node_eval (root, value, 0.0);
}

/* Evaluate the expression at x.  A point where it is undefined may still have
 * a limit: sin(x)/x is 0/0 at x = 0 but tends to 1.  In that case the value is
 * sampled on both sides at shrinking distances and the value they agree on is
 * used.  A real pole, such as 1/x or tan(x), does not settle on one value, so
 * NaN is returned and the curve is broken there. */
static gdouble
math_eval_at (const MathNode *root, gdouble value, gdouble span,
	      gboolean polar)
{
  gdouble y = math_eval_variable (root, value, polar);
  gdouble h;
  gint i;

  if (isfinite (y))
    return y;

  h = span * 1e-4;

  for (i = 0; i < 8; i++)
    {
      gdouble left = math_eval_variable (root, value - h, polar);
      gdouble right = math_eval_variable (root, value + h, polar);

      if (isfinite (left) && isfinite (right))
	{
	  gdouble scale = MAX (1.0, MAX (fabs (left), fabs (right)));

	  /* Both sides meet, so the hole can be filled in. */
	  if (fabs (left - right) <= 1e-6 * scale)
	    return (left + right) / 2.0;
	}

      h *= 0.1;
    }

  return NAN;
}

static gint
compare_doubles (gconstpointer a, gconstpointer b)
{
  gdouble da = *(const gdouble *) a;
  gdouble db = *(const gdouble *) b;

  if (da < db)
    return -1;
  if (da > db)
    return 1;
  return 0;
}

/* Number of samples used to draw a math plot. */
#define MATH_SAMPLES 320

/* Sample the active function over the stored range.  out[] receives
 * MATH_SAMPLES + 1 values, with NaN where the function is undefined, and the
 * return value is the largest magnitude.  A pole can be orders of magnitude
 * larger than the rest of the curve, so the range is capped near the median
 * to keep the shape readable.  A point that is undefined but has a limit,
 * such as sin(x)/x at zero, is filled in by math_eval_at(). */
static gdouble
math_sample (const ScreenatorFrameShape *shape, gdouble *out, gboolean polar)
{
  gdouble values[MATH_SAMPLES + 1];
  gdouble lo = shape->xmin;
  gdouble hi = shape->xmax;
  gdouble span, maxabs = 0.0, median_abs;
  MathNode *root;
  gchar *error = NULL;
  gint n = 0;
  gint i;

  if (!(hi > lo))
    return 0.0;

  root = math_parse (shape->expression, &error);
  g_free (error);

  if (!root)
    return 0.0;

  span = hi - lo;

  for (i = 0; i <= MATH_SAMPLES; i++)
    {
      gdouble value = lo + span * i / MATH_SAMPLES;
      gdouble y = math_eval_at (root, value, span, polar);

      out[i] = y;

      if (isfinite (y))
	{
	  values[n++] = fabs (y);
	  maxabs = MAX (maxabs, fabs (y));
	}
    }

  math_node_free (root);

  /* A constant zero still draws a line in the middle of the frame. */
  if (maxabs < 1e-9)
    maxabs = 1.0;

  if (n > 1)
    {
      gdouble *sorted = g_new (gdouble, n);

      memcpy (sorted, values, n * sizeof (gdouble));
      qsort (sorted, n, sizeof (gdouble), compare_doubles);
      median_abs = sorted[n / 2];
      g_free (sorted);

      if (median_abs > 1e-9 && maxabs > 20.0 * median_abs)
	maxabs = 20.0 * median_abs;
    }

  return maxabs;
}

/* TRUE when the node is a call to the named function. */
static gboolean
math_node_is_function (const MathNode *node, const gchar *name)
{
  return node && node->type == MATH_NODE_FUNCTION &&
	 strcmp (math_functions[node->function].name, name) == 0;
}

/* Add a delta root once, so a constant argument or two identical deltas do
 * not draw several arrows in the same place. */
static void
math_add_delta_root (GArray *roots, gdouble root, gdouble tolerance)
{
  guint i;

  for (i = 0; i < roots->len; i++)
    if (fabs (g_array_index (roots, gdouble, i) - root) <= tolerance)
      return;

  g_array_append_val (roots, root);
}

/* Collect the values of the active variable where a delta() argument is
 * zero.  A sign change between two samples is interpolated; a run of exact
 * zeros, such as delta(0), contributes one root at the middle of the run. */
static void
math_collect_delta_roots (const MathNode *node, gdouble lo, gdouble span,
			  gboolean polar, GArray *roots)
{
  if (!node)
    return;

  if (math_node_is_function (node, "delta"))
    {
      gdouble value = lo;
      gdouble arg = math_eval_variable (node->left, value, polar);
      gdouble zero_start = lo;
      gboolean in_zero = isfinite (arg) && arg == 0.0;
      gint i;

      for (i = 1; i <= MATH_SAMPLES; i++)
	{
	  gdouble next_value = lo + span * i / MATH_SAMPLES;
	  gdouble next_arg =
	    math_eval_variable (node->left, next_value, polar);

	  if (isfinite (next_arg) && next_arg == 0.0)
	    {
	      if (!in_zero)
		{
		  in_zero = TRUE;
		  zero_start = next_value;
		}
	    }
	  else
	    {
	      if (in_zero)
		{
		  gdouble root = (zero_start + value) / 2.0;

		  math_add_delta_root (roots, root, span * 1e-6);
		  in_zero = FALSE;
		}

	      if (isfinite (arg) && isfinite (next_arg) &&
		  arg != 0.0 && next_arg != 0.0 &&
		  ((arg < 0.0 && next_arg > 0.0) ||
		   (arg > 0.0 && next_arg < 0.0)))
		{
		  gdouble root = value +
		    (0.0 - arg) / (next_arg - arg) *
		    (next_value - value);

		  math_add_delta_root (roots, root, span * 1e-6);
		}
	    }

	  value = next_value;
	  arg = next_arg;
	}

      if (in_zero)
	{
	  gdouble root = (zero_start + value) / 2.0;

	  math_add_delta_root (roots, root, span * 1e-6);
	}

      /* A delta inside a delta is not meaningful; the argument has already
       * been sampled above. */
      return;
    }

  math_collect_delta_roots (node->left, lo, span, polar, roots);
  math_collect_delta_roots (node->right, lo, span, polar, roots);
}

/* Draw a V-shaped arrow head at the tip, pointing along (ux, uy). */
static void
math_draw_arrow_head (cairo_t *cr, gdouble tip_x, gdouble tip_y,
		      gdouble ux, gdouble uy, gdouble size)
{
  gdouble px = -uy;
  gdouble py = ux;
  gdouble base_x = tip_x - ux * size;
  gdouble base_y = tip_y - uy * size;
  gdouble half = size * 0.55;

  cairo_move_to (cr, tip_x, tip_y);
  cairo_line_to (cr, base_x + px * half, base_y + py * half);
  cairo_move_to (cr, tip_x, tip_y);
  cairo_line_to (cr, base_x - px * half, base_y - py * half);
}

/* Draw the spikes of every delta() in the expression.  A rectangular plot
 * gets a vertical arrow at the zero of the argument; a polar plot gets a
 * radial arrow at that angle. */
static void
frame_draw_math_deltas (ScreenatorData *data, cairo_t *cr,
			const ScreenatorFrameShape *shape, gdouble baseline)
{
  GArray *roots;
  MathNode *root;
  gchar *error = NULL;
  GdkRGBA color = data->pen_color;
  gdouble lo = shape->xmin;
  gdouble span = shape->xmax - shape->xmin;
  gdouble line_width;
  gdouble head;
  gdouble max_head;
  guint i;

  if (!(span > 0.0))
    return;

  root = math_parse (shape->expression, &error);
  g_free (error);

  if (!root)
    return;

  roots = g_array_new (FALSE, FALSE, sizeof (gdouble));
  math_collect_delta_roots (root, lo, span, shape->polar, roots);
  math_node_free (root);

  if (roots->len == 0)
    {
      g_array_free (roots, TRUE);
      return;
    }

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  line_width = MAX (1, (gint) data->pen_width);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  head = CLAMP (line_width * 4.0, 8.0, 18.0);
  max_head = shape->polar
    ? MIN (shape->frame.w, shape->frame.h) * 0.25
    : shape->frame.h * 0.25;
  head = MIN (head, max_head);

  for (i = 0; i < roots->len; i++)
    {
      gdouble value = g_array_index (roots, gdouble, i);

      if (shape->polar)
	{
	  gdouble radius = MIN (shape->frame.w, shape->frame.h) / 2.0 * 0.9;
	  gdouble ux = cos (value);
	  gdouble uy = -sin (value);
	  gdouble tip_x = radius * ux;
	  gdouble tip_y = radius * uy;

	  cairo_move_to (cr, 0.0, 0.0);
	  cairo_line_to (cr, tip_x, tip_y);
	  math_draw_arrow_head (cr, tip_x, tip_y, ux, uy, head);
	}
      else
	{
	  gdouble x = -shape->frame.w / 2.0 +
	    ((value - lo) / span) * shape->frame.w;
	  gdouble tip_y = -shape->frame.h / 2.0 * 0.9;

	  cairo_move_to (cr, x, CLAMP (baseline,
				       -shape->frame.h / 2.0,
				       shape->frame.h / 2.0));
	  cairo_line_to (cr, x, tip_y);
	  math_draw_arrow_head (cr, x, tip_y, 0.0, -1.0, head);
	}
    }

  cairo_stroke (cr);
  g_array_free (roots, TRUE);
}

/* Plot y = f(x).  The x range comes from the Math Function dialog and the y
 * range is scaled to fill the frame. */
static void
frame_draw_rect_math (ScreenatorData *data, cairo_t *cr,
		      const ScreenatorFrameShape *shape)
{
  gdouble ys[MATH_SAMPLES + 1];
  gdouble maxabs = math_sample (shape, ys, FALSE);
  gdouble min = G_MAXDOUBLE;
  gdouble max = -G_MAXDOUBLE;
  gdouble range;
  GdkRGBA color = data->pen_color;
  gboolean pen_down = FALSE;
  gint i;

  if (shape->frame.w < 1.0 || shape->frame.h < 1.0 || maxabs <= 0.0)
    return;

  /* Scale the real minimum and maximum of the curve to the frame, so a
   * positive function fills the frame from the bottom handles to the top
   * instead of being centred around zero. */
  for (i = 0; i <= MATH_SAMPLES; i++)
    if (isfinite (ys[i]) && fabs (ys[i]) <= maxabs * 1.02)
      {
	min = MIN (min, ys[i]);
	max = MAX (max, ys[i]);
      }

  if (max < min)
    return;

  range = max - min;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, MAX (1, (gint) data->pen_width));
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  for (i = 0; i <= MATH_SAMPLES; i++)
    {
      gdouble lx = -shape->frame.w / 2.0 +
	(i / (gdouble) MATH_SAMPLES) * shape->frame.w;
      /* A constant curve sits on the bottom edge, so a delta spike can use
       * the full height of the frame. */
      gdouble ly = range > 1e-9
	? shape->frame.h / 2.0 -
	  ((ys[i] - min) / range) * shape->frame.h
	: shape->frame.h / 2.0;

      /* Break the path at undefined points and at poles. */
      if (!isfinite (ys[i]) || fabs (ys[i]) > maxabs * 1.02)
	{
	  pen_down = FALSE;
	  continue;
	}

      if (!pen_down)
	{
	  cairo_move_to (cr, lx, ly);
	  pen_down = TRUE;
	}
      else
	cairo_line_to (cr, lx, ly);
    }

  cairo_stroke (cr);
  frame_draw_math_deltas (data, cr, shape,
			  range > 1e-9
			  ? shape->frame.h / 2.0 -
			    ((0.0 - min) / range) * shape->frame.h
			  : shape->frame.h / 2.0);
}

/* Plot r = f(theta) in polar coordinates.  The angle runs over the stored
 * theta range, and one scale is used for both axes so the curve stays round
 * even when the frame is not square. */
static void
frame_draw_polar_math (ScreenatorData *data, cairo_t *cr,
		       const ScreenatorFrameShape *shape)
{
  gdouble rs[MATH_SAMPLES + 1];
  gdouble maxabs = math_sample (shape, rs, TRUE);
  gdouble lo = shape->xmin;
  gdouble span = shape->xmax - shape->xmin;
  gdouble scale;
  GdkRGBA color = data->pen_color;
  gboolean pen_down = FALSE;
  gint i;

  if (shape->frame.w < 1.0 || shape->frame.h < 1.0 || maxabs <= 0.0)
    return;

  scale = MIN (shape->frame.w, shape->frame.h) / 2.0 / maxabs;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, MAX (1, (gint) data->pen_width));
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  for (i = 0; i <= MATH_SAMPLES; i++)
    {
      gdouble theta = lo + span * i / MATH_SAMPLES;
      gdouble r = rs[i];
      gdouble lx, ly;

      /* Break the path at undefined points and at poles. */
      if (!isfinite (r) || fabs (r) > maxabs * 1.02)
	{
	  pen_down = FALSE;
	  continue;
	}

      lx = r * cos (theta) * scale;
      ly = -r * sin (theta) * scale;

      if (!pen_down)
	{
	  cairo_move_to (cr, lx, ly);
	  pen_down = TRUE;
	}
      else
	cairo_line_to (cr, lx, ly);
    }

  cairo_stroke (cr);
  frame_draw_math_deltas (data, cr, shape, 0.0);
}

/* Draw the Math tool's plot in the selected coordinate system. */
static void
frame_draw_math (ScreenatorData *data, cairo_t *cr,
		 const ScreenatorFrameShape *shape)
{
  if (shape->polar)
    frame_draw_polar_math (data, cr, shape);
  else
    frame_draw_rect_math (data, cr, shape);
}

/* Draw the parallel lines: the frame width is divided evenly between the
 * lines, which run vertically, and the current line thickness is used for
 * every one of them. */
static void
frame_draw_bars (ScreenatorData *data, cairo_t *cr,
		 const ScreenatorFrameShape *shape)
{
  GdkRGBA color = data->pen_color;
  gint count = CLAMP (shape->count, 1, 40);
  gint line_width = MAX (1, (gint) data->pen_width);
  gint i;
  gboolean top;
  gboolean bottom;
  gboolean heads = FALSE;
  gdouble half = 0.0;
  gdouble len = 0.0;

  if (shape->frame.w < 1.0 || shape->frame.h < 1.0)
    return;

  top = shape->arrows == SCREENATOR_BARS_ARROWS_TOP ||
	shape->arrows == SCREENATOR_BARS_ARROWS_BOTH;
  bottom = shape->arrows == SCREENATOR_BARS_ARROWS_BOTTOM ||
	   shape->arrows == SCREENATOR_BARS_ARROWS_BOTH;

  if (shape->arrows != SCREENATOR_BARS_ARROWS_NONE)
    {
      gdouble w = MAX (1, line_width) * 0.5 + ARROW_HEAD_EXTRA_WIDTH;
      gdouble spacing = shape->frame.w / count;

      /* Long and narrow, so the heads read as sharp arrows rather than
       * short triangles, but keep the head short enough on long lines.  The
       * base is still clamped to the line spacing. */
      half = MIN (1.5 * w, spacing * 0.42);
      len = MIN (6.0 * w, shape->frame.h * 0.28);
      len = MIN (len, half * 4.0);
      heads = half >= 1.0 && len >= 2.0;
    }

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);

  for (i = 0; i < count; i++)
    {
      gdouble lx = -shape->frame.w / 2.0 +
	(i + 0.5) * shape->frame.w / count;
      gdouble y0 = -shape->frame.h / 2.0;
      gdouble y1 = shape->frame.h / 2.0;

      /* Stop the shaft at the base of an arrowhead, so the head is the end
       * of the line instead of the line running through its point. */
      if (heads && top)
	y0 += len;
      if (heads && bottom)
	y1 -= len;

      if (y1 - y0 < 1.0)
	{
	  y0 = -shape->frame.h / 2.0;
	  y1 = shape->frame.h / 2.0;
	}

      cairo_move_to (cr, lx, y0);
      cairo_line_to (cr, lx, y1);
    }

  cairo_stroke (cr);

  /* Optional arrowheads at the top and/or bottom end of every line.  They
   * point outwards and are clamped so neighbouring heads do not overlap when
   * the lines are close together. */
  if (heads)
    {
      for (i = 0; i < count; i++)
	{
	  gdouble lx = -shape->frame.w / 2.0 +
	    (i + 0.5) * shape->frame.w / count;

	  if (top)
	    {
	      cairo_move_to (cr, lx, -shape->frame.h / 2.0);
	      cairo_line_to (cr, lx - half,
			     -shape->frame.h / 2.0 + len);
	      cairo_line_to (cr, lx + half,
			     -shape->frame.h / 2.0 + len);
	      cairo_close_path (cr);
	    }

	  if (bottom)
	    {
	      cairo_move_to (cr, lx, shape->frame.h / 2.0);
	      cairo_line_to (cr, lx - half,
			     shape->frame.h / 2.0 - len);
	      cairo_line_to (cr, lx + half,
			     shape->frame.h / 2.0 - len);
	      cairo_close_path (cr);
	    }
	}

      cairo_fill (cr);
    }
}

/* Random Signal: a deterministic random waveform inside the frame.  The
 * generation seed is stored with the shape, so moving, resizing or rotating it
 * does not change the signal.  Smoothness 1 is raw noise (the sharpest) and 10
 * is a wide Gaussian filter with a smooth cubic curve (the smoothest). */
#define RANDOM_SIGNAL_SAMPLES 192
#define RANDOM_SIGNAL_PAD 56
#define RANDOM_SIGNAL_TOTAL (RANDOM_SIGNAL_SAMPLES + 2 * RANDOM_SIGNAL_PAD)

/* Peak height of the signal as a fraction of the frame half-height.  Keeping
 * it below 1 leaves the curve closer to its mean instead of spanning the whole
 * frame. */
#define RANDOM_SIGNAL_AMPLITUDE 0.60

static guint32
random_signal_next (guint32 *state)
{
  guint32 x = *state;

  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static void
frame_draw_random (ScreenatorData *data, cairo_t *cr,
		   const ScreenatorFrameShape *shape)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);
  gint smooth = CLAMP ((gint) round (shape->extra), 1, 16);
  gdouble sigma = (smooth - 1) * 1.2;
  gint radius = (gint) ceil (3.0 * sigma);
  guint32 state = shape->seed ? shape->seed : 1u;
  gdouble noise[RANDOM_SIGNAL_TOTAL];
  gdouble values[RANDOM_SIGNAL_SAMPLES];
  gdouble xs[RANDOM_SIGNAL_SAMPLES];
  gdouble ys[RANDOM_SIGNAL_SAMPLES];
  gdouble mean = 0.0;
  gdouble peak = 0.0;
  gdouble half_h;
  gint i, j;

  if (shape->frame.w < 4.0 || shape->frame.h < 4.0)
    return;

  /* Extra samples on both sides keep the Gaussian filter free of edge
   * effects.  The middle RANDOM_SIGNAL_SAMPLES are the signal. */
  for (i = 0; i < RANDOM_SIGNAL_TOTAL; i++)
    noise[i] = (random_signal_next (&state) /
		(gdouble) G_MAXUINT32) * 2.0 - 1.0;

  if (radius > 0)
    {
      gdouble weights[2 * RANDOM_SIGNAL_PAD + 1];
      gdouble sumw = 0.0;

      for (j = -radius; j <= radius; j++)
	{
	  gdouble w = exp (-0.5 * (j / sigma) * (j / sigma));

	  weights[j + radius] = w;
	  sumw += w;
	}

      for (i = 0; i < RANDOM_SIGNAL_SAMPLES; i++)
	{
	  gdouble sum = 0.0;
	  gint center = i + RANDOM_SIGNAL_PAD;

	  for (j = -radius; j <= radius; j++)
	    sum += noise[center + j] * weights[j + radius];

	  values[i] = sum / sumw;
	}
    }
  else
    {
      for (i = 0; i < RANDOM_SIGNAL_SAMPLES; i++)
	values[i] = noise[i + RANDOM_SIGNAL_PAD];
    }

  /* Centre the curve on its mean and scale its largest deviation to a
   * fraction of the frame, so it varies less around the centre. */
  for (i = 0; i < RANDOM_SIGNAL_SAMPLES; i++)
    mean += values[i];
  mean /= RANDOM_SIGNAL_SAMPLES;

  for (i = 0; i < RANDOM_SIGNAL_SAMPLES; i++)
    peak = MAX (peak, fabs (values[i] - mean));

  half_h = shape->frame.h / 2.0 - line_width / 2.0;

  for (i = 0; i < RANDOM_SIGNAL_SAMPLES; i++)
    {
      gdouble value = peak > 1e-9
	? (values[i] - mean) / peak * RANDOM_SIGNAL_AMPLITUDE
	: 0.0;

      xs[i] = -shape->frame.w / 2.0 +
	(i / (gdouble) (RANDOM_SIGNAL_SAMPLES - 1)) * shape->frame.w;
      ys[i] = -value * half_h;
    }

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (smooth > 1)
    {
      /* Catmull-Rom through the samples: the curve is smooth between them
       * and has no straight-segment corners. */
      cairo_move_to (cr, xs[0], ys[0]);

      for (i = 1; i < RANDOM_SIGNAL_SAMPLES; i++)
	{
	  gint i0 = MAX (i - 2, 0);
	  gint i1 = i - 1;
	  gint i2 = i;
	  gint i3 = MIN (i + 1, RANDOM_SIGNAL_SAMPLES - 1);
	  gdouble c1x = xs[i1] + (xs[i2] - xs[i0]) / 6.0;
	  gdouble c1y = ys[i1] + (ys[i2] - ys[i0]) / 6.0;
	  gdouble c2x = xs[i2] - (xs[i3] - xs[i1]) / 6.0;
	  gdouble c2y = ys[i2] - (ys[i3] - ys[i1]) / 6.0;

	  cairo_curve_to (cr, c1x, c1y, c2x, c2y, xs[i2], ys[i2]);
	}
    }
  else
    {
      cairo_move_to (cr, xs[0], ys[0]);

      for (i = 1; i < RANDOM_SIGNAL_SAMPLES; i++)
	cairo_line_to (cr, xs[i], ys[i]);
    }

  cairo_stroke (cr);
}

/* Draw a text frame at its rotation and font size. */
static void
frame_draw_text (ScreenatorData *data, cairo_t *cr,
		 const ScreenatorFrameShape *shape)
{
  PangoLayout *layout;
  GdkRGBA color = shape->color;

  if (!shape->text || !*shape->text)
    return;

  layout = frame_text_layout (cr, shape);

  color.alpha *= data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);

  cairo_move_to (cr,
		 -shape->frame.w / 2.0 - shape->text_off_x,
		 -shape->frame.h / 2.0 - shape->text_off_y);
  pango_cairo_show_layout (cr, layout);

  g_object_unref (layout);
}

/* Draw a placed frame shape.  The cairo context is rotated around the frame
 * centre, so every shape is drawn in local coordinates. */
void
draw_frame_shape (ScreenatorData *data, cairo_t *cr,
		  const ScreenatorFrameShape *shape)
{
  const ScreenatorFrame *frame;
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);

  if (!shape)
    return;

  frame = &shape->frame;

  if ((shape->type == SCREENATOR_SHAPE_ELLIPSE ||
       shape->type == SCREENATOR_SHAPE_ROUNDED_RECTANGLE) &&
      (frame->w < 1.0 || frame->h < 1.0))
    return;

  cairo_save (cr);
  cairo_translate (cr, frame->cx, frame->cy);
  cairo_rotate (cr, frame->rotation);

  switch (shape->type)
    {
    case SCREENATOR_SHAPE_MATH:
      frame_draw_math (data, cr, shape);
      cairo_restore (cr);
      return;
    case SCREENATOR_SHAPE_BARS:
      frame_draw_bars (data, cr, shape);
      cairo_restore (cr);
      return;
    case SCREENATOR_SHAPE_RANDOM:
      frame_draw_random (data, cr, shape);
      cairo_restore (cr);
      return;
    case SCREENATOR_SHAPE_TEXT:
      frame_draw_text (data, cr, shape);
      cairo_restore (cr);
      return;
    default:
      break;
    }

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (shape->type == SCREENATOR_SHAPE_ELLIPSE)
    {
      if (data->shape_fill_enabled)
	{
	  GdkRGBA fill = data->shape_fill_color;

	  ellipse_build_path (cr, 0.0, 0.0,
			      frame->w / 2.0, frame->h / 2.0);

	  fill.alpha = data->opacity;
	  gdk_cairo_set_source_rgba (cr, &fill);
	  cairo_fill (cr);
	  gdk_cairo_set_source_rgba (cr, &color);
	}

      ellipse_stroke_outside (cr, 0.0, 0.0,
			      frame->w / 2.0, frame->h / 2.0, line_width);
    }
  else if (shape->type == SCREENATOR_SHAPE_ROUNDED_RECTANGLE)
    {
      if (data->shape_fill_enabled)
	{
	  GdkRGBA fill = data->shape_fill_color;

	  rounded_rect_path (cr, -frame->w / 2.0, -frame->h / 2.0,
			     frame->w / 2.0, frame->h / 2.0,
			     shape->extra);

	  fill.alpha = data->opacity;
	  gdk_cairo_set_source_rgba (cr, &fill);
	  cairo_fill (cr);
	  gdk_cairo_set_source_rgba (cr, &color);
	}

      rounded_rect_stroke_outside (cr,
				   -frame->w / 2.0, -frame->h / 2.0,
				   frame->w / 2.0, frame->h / 2.0,
				   shape->extra, line_width);
    }
  else
    {
      cairo_restore (cr);
      return;
    }

  cairo_restore (cr);
}

/* Bounding box of a frame shape, padded for the stroke width and for the
 * handles.  A circle around the frame keeps the maths simple and only makes
 * the invalidated area a little larger. */
void
frame_shape_get_bounds (const ScreenatorFrameShape *shape, gint pad,
			GdkRectangle *bounds)
{
  gdouble r;

  if (!shape)
    {
      bounds->x = bounds->y = bounds->width = bounds->height = 0;
      return;
    }

  r = sqrt (shape->frame.w * shape->frame.w +
	    shape->frame.h * shape->frame.h) / 2.0;
  r += FRAME_HANDLE_OFFSET + pad;

  bounds->x = (gint) floor (shape->frame.cx - r);
  bounds->y = (gint) floor (shape->frame.cy - r);
  bounds->width = (gint) ceil (2.0 * r);
  bounds->height = (gint) ceil (2.0 * r);
}

/* Commit one editable frame shape to the backbuffer.  An empty text or a
 * frame that was never given a size is dropped without drawing anything. */
void
frame_finish (ScreenatorData *data, ScreenatorDeviceData *devdata)
{
  GdkRectangle bounds;
  gint pad = (gint) data->pen_width * 2 + FRAME_HANDLE_MARGIN;
  gboolean drawable;

  if (!devdata || !devdata->frame_active)
    return;

  frame_shape_get_bounds (&devdata->frame_shape, pad, &bounds);

  drawable = devdata->frame_shape.frame.w >= 4.0 &&
	     devdata->frame_shape.frame.h >= 4.0;

  if (devdata->frame_shape.type == SCREENATOR_SHAPE_TEXT)
    drawable = drawable && devdata->frame_shape.text &&
	       *devdata->frame_shape.text;

  devdata->frame_active = FALSE;
  devdata->frame_drag = SCREENATOR_FRAME_HANDLE_NONE;

  if (drawable)
    {
      cairo_t *cr;

      snap_undo_state (data);
      cr = cairo_create (data->backbuffer);
      draw_frame_shape (data, cr, &devdata->frame_shape);
      cairo_destroy (cr);
      paper_record_frame_shape (data, &devdata->frame_shape);

      screenator_mark_modified (data);
      data->painted = 1;
    }

  frame_shape_clear (&devdata->frame_shape);

  if (data->win && bounds.width > 0 && bounds.height > 0)
    {
      screenator_paper_mark_ink (data, &bounds);
      screenator_invalidate_rect (data, &bounds);
    }
}

/* Commit every editable frame shape, e.g. when painting mode ends or another
 * tool is chosen. */
void
frame_finish_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  if (!data->devdatatable)
    return;

  if (data->suspend_frame_finish)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    frame_finish (data, value);
}


/* Recompute the automatic handles of every node the user has not edited.
 * The tangent matches the Catmull-Rom spline that Screenator used before the
 * handles were editable, so a freshly placed spline looks the same as it
 * always did.  A short tangent is stretched to a minimum length so the handle
 * stays big enough to grab when nodes are close together. */
void
spline_update_auto (GArray *nodes)
{
  const gdouble min_handle = 12.0;
  guint i, n;

  if (!nodes)
    return;

  n = nodes->len;

  for (i = 0; i < n; i++)
    {
      ScreenatorSplineNode *node =
	&g_array_index (nodes, ScreenatorSplineNode, i);
      GdkPoint prev, next;
      gdouble tx, ty, len;

      if (node->manual)
	continue;

      if (n == 1)
	{
	  node->in = node->point;
	  node->out = node->point;
	  continue;
	}

      prev = g_array_index (nodes, ScreenatorSplineNode,
			    i > 0 ? i - 1 : i).point;
      next = g_array_index (nodes, ScreenatorSplineNode,
			    i + 1 < n ? i + 1 : i).point;

      tx = (next.x - prev.x) / 6.0;
      ty = (next.y - prev.y) / 6.0;
      len = sqrt (tx * tx + ty * ty);

      /* The endpoints of a two node spline stay on the chord, so stretching
       * their handles does not bend the straight line between the nodes. */
      if (len > 0.0 && len < min_handle)
	{
	  tx *= min_handle / len;
	  ty *= min_handle / len;
	}
      else if (len == 0.0)
	{
	  GdkPoint other = g_array_index (nodes, ScreenatorSplineNode,
					  i + 1 < n ? i + 1 : i - 1).point;
	  gdouble dx = other.x - node->point.x;
	  gdouble dy = other.y - node->point.y;

	  len = sqrt (dx * dx + dy * dy);
	  if (len > 0.0)
	    {
	      tx = dx * min_handle / len;
	      ty = dy * min_handle / len;
	    }
	}

      node->out.x = (gint) round (node->point.x + tx);
      node->out.y = (gint) round (node->point.y + ty);
      node->in.x = (gint) round (node->point.x - tx);
      node->in.y = (gint) round (node->point.y - ty);
    }
}


/* Draw the spline through the given nodes.  Every node is an on-curve point
 * and its two handles are the Bezier control points of the neighbouring
 * segments, so the curve always passes exactly through the placed nodes. */
void
draw_spline (ScreenatorData *data, cairo_t *cr, GArray *nodes)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);
  guint i, n;

  if (!nodes || nodes->len == 0)
    return;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  n = nodes->len;

  if (n == 1)
    {
      GdkPoint p = g_array_index (nodes, ScreenatorSplineNode, 0).point;

      cairo_arc (cr, p.x, p.y, line_width / 2.0, 0, 2 * G_PI);
      cairo_fill (cr);
      return;
    }

  {
    GdkPoint p0 = g_array_index (nodes, ScreenatorSplineNode, 0).point;

    cairo_move_to (cr, p0.x, p0.y);
  }

  for (i = 0; i < n - 1; i++)
    {
      ScreenatorSplineNode *a =
	&g_array_index (nodes, ScreenatorSplineNode, i);
      ScreenatorSplineNode *b =
	&g_array_index (nodes, ScreenatorSplineNode, i + 1);

      cairo_curve_to (cr,
		      a->out.x, a->out.y,
		      b->in.x, b->in.y,
		      b->point.x, b->point.y);
    }

  cairo_stroke (cr);
}


/* Bounding box of the spline, padded for the stroke width.  The control
 * polygon of every segment is a superset of the curve, so its box covers the
 * whole stroke and the editable handles. */
void
spline_get_bounds (ScreenatorData *data, GArray *nodes, GdkRectangle *bounds)
{
  gint pad = (gint) data->pen_width * 2 + 4;
  gdouble minx, miny, maxx, maxy;
  guint i, n;

  if (!nodes || nodes->len == 0)
    {
      bounds->x = bounds->y = bounds->width = bounds->height = 0;
      return;
    }

  n = nodes->len;
  {
    GdkPoint p0 = g_array_index (nodes, ScreenatorSplineNode, 0).point;

    minx = maxx = p0.x;
    miny = maxy = p0.y;
  }

  for (i = 0; i < n; i++)
    {
      ScreenatorSplineNode *node =
	&g_array_index (nodes, ScreenatorSplineNode, i);

      minx = MIN (minx, MIN (node->point.x, MIN (node->in.x, node->out.x)));
      miny = MIN (miny, MIN (node->point.y, MIN (node->in.y, node->out.y)));
      maxx = MAX (maxx, MAX (node->point.x, MAX (node->in.x, node->out.x)));
      maxy = MAX (maxy, MAX (node->point.y, MAX (node->in.y, node->out.y)));
    }

  bounds->x = (gint) floor (minx) - pad;
  bounds->y = (gint) floor (miny) - pad;
  bounds->width = (gint) ceil (maxx) - (gint) floor (minx) + 2 * pad;
  bounds->height = (gint) ceil (maxy) - (gint) floor (miny) + 2 * pad;
}


/* Drop a spline that is still being placed, e.g. when painting mode ends or
 * another tool is chosen.  The placed nodes are discarded; nothing is
 * committed to the backbuffer. */
void
spline_cancel_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;
  gboolean had_preview = FALSE;

  if (!data->devdatatable)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    {
      ScreenatorDeviceData *devdata = value;

      if (devdata->shape_active)
	had_preview = TRUE;
      devdata->shape_active = FALSE;
      devdata->spline_node_drag = FALSE;
      devdata->spline_handle_drag = FALSE;
      devdata->spline_finish_pending = FALSE;
      if (devdata->shape_points)
	g_array_set_size (devdata->shape_points, 0);
    }

  if (had_preview && data->win)
    gdk_window_invalidate_rect (gtk_widget_get_window (data->win), NULL, 0);
}


/* Margin around the star that covers the outer handles and their grips.  It is
 * added to the radius whenever the preview has to be invalidated. */
#define STAR_HANDLE_MARGIN 64

/* Build the closed star polygon on the current cairo path.  The vertices
 * alternate between the outer and inner radius, so a full turn covers
 * 2 * points vertices. */
static void
star_build_path (cairo_t *cr, const ScreenatorStar *star)
{
  gint i, n;
  gdouble inner;

  n = star->points * 2;
  inner = CLAMP (star->inner, 0.0, 1.0);

  for (i = 0; i < n; i++)
    {
      gdouble angle = star->rotation + i * G_PI / star->points;
      gdouble r = (i % 2 == 0) ? star->radius : star->radius * inner;
      gdouble scale_x = star->scale_x > 0.0 ? star->scale_x : 1.0;
      gdouble scale_y = star->scale_y > 0.0 ? star->scale_y : 1.0;
      gdouble x = star->cx + r * cos (angle) * scale_x;
      gdouble y = star->cy + r * sin (angle) * scale_y;

      if (i == 0)
	cairo_move_to (cr, x, y);
      else
	cairo_line_to (cr, x, y);
    }

  cairo_close_path (cr);
}


/* Stroke the star but keep only the part outside its border. */
static void
star_stroke_outside (cairo_t *cr, const ScreenatorStar *star,
		     gint line_width)
{
  gdouble scale_x = star->scale_x > 0.0 ? star->scale_x : 1.0;
  gdouble scale_y = star->scale_y > 0.0 ? star->scale_y : 1.0;
  gdouble rx = MAX (star->radius * scale_x, 1.0) + line_width + 8.0;
  gdouble ry = MAX (star->radius * scale_y, 1.0) + line_width + 8.0;

  cairo_save (cr);
  cairo_new_path (cr);
  cairo_rectangle (cr, star->cx - rx, star->cy - ry, 2.0 * rx, 2.0 * ry);
  star_build_path (cr, star);
  cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
  cairo_clip (cr);
  cairo_new_path (cr);
  star_build_path (cr, star);
  /* Only the outside half survives the clip. */
  cairo_set_line_width (cr, 2.0 * line_width);
  cairo_stroke (cr);
  cairo_restore (cr);
}


/* Draw the star with the current pen colour and, when shape filling is on,
 * the shape fill colour. */
void
draw_star (ScreenatorData *data, cairo_t *cr, const ScreenatorStar *star)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);

  if (!star || star->points < 3 || star->radius < 1.0)
    return;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (data->shape_fill_enabled)
    {
      GdkRGBA fill = data->shape_fill_color;

      star_build_path (cr, star);

      fill.alpha = data->opacity;
      gdk_cairo_set_source_rgba (cr, &fill);
      cairo_fill (cr);
      gdk_cairo_set_source_rgba (cr, &color);
    }

  star_stroke_outside (cr, star, line_width);
}


/* Bounding box of the star, padded for the stroke width and for the handles
 * when "pad" includes them. */
void
star_get_bounds (const ScreenatorStar *star, gint pad, GdkRectangle *bounds)
{
  if (!star)
    {
      bounds->x = bounds->y = bounds->width = bounds->height = 0;
      return;
    }

  /* A star that is still being dragged out has no radius yet; keep a small
   * box around the centre so its handles are erased when it is dropped. */
  {
    gdouble scale_x = star->scale_x > 0.0 ? star->scale_x : 1.0;
    gdouble scale_y = star->scale_y > 0.0 ? star->scale_y : 1.0;
    gdouble rx = MAX (star->radius * scale_x, 8.0) + pad;
    gdouble ry = MAX (star->radius * scale_y, 8.0) + pad;

    bounds->x = (gint) floor (star->cx - rx);
    bounds->y = (gint) floor (star->cy - ry);
    bounds->width = (gint) ceil (2.0 * rx);
    bounds->height = (gint) ceil (2.0 * ry);
  }
}


/* Commit one editable star to the backbuffer.  A star whose radius never grew
 * past the click threshold is dropped without drawing anything. */
void
star_finish (ScreenatorData *data, ScreenatorDeviceData *devdata)
{
  GdkRectangle bounds;
  gint pad = (gint) data->pen_width * 2 + STAR_HANDLE_MARGIN;

  if (!devdata || !devdata->star_active)
    return;

  star_get_bounds (&devdata->star, pad, &bounds);
  devdata->star_active = FALSE;
  devdata->star_drag = SCREENATOR_STAR_HANDLE_NONE;

  if (devdata->star.radius >= 8.0)
    {
      cairo_t *cr;

      snap_undo_state (data);
      cr = cairo_create (data->backbuffer);
      draw_star (data, cr, &devdata->star);
      cairo_destroy (cr);
      paper_record_star (data, &devdata->star);

      screenator_mark_modified (data);
      data->painted = 1;
    }

  if (data->win && bounds.width > 0 && bounds.height > 0)
    {
      screenator_paper_mark_ink (data, &bounds);
      screenator_invalidate_rect (data, &bounds);
    }
}


/* Commit every editable star, e.g. when painting mode ends or another tool is
 * chosen. */
void
star_finish_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  if (!data->devdatatable)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    star_finish (data, value);
}


/* Build the triangle path from its three vertices. */
static void
triangle_build_path (cairo_t *cr, const ScreenatorTriangle *triangle)
{
  cairo_move_to (cr, triangle->v[0].x, triangle->v[0].y);
  cairo_line_to (cr, triangle->v[1].x, triangle->v[1].y);
  cairo_line_to (cr, triangle->v[2].x, triangle->v[2].y);
  cairo_close_path (cr);
}

/* Build the open polyline drawn while the triangle is being placed.  One
 * placed vertex draws a single edge to the pointer; two placed vertices draw
 * both edges to the pointer. */
static void
triangle_build_partial_path (cairo_t *cr,
			     const ScreenatorTriangle *triangle,
			     guint vertices)
{
  cairo_move_to (cr, triangle->v[0].x, triangle->v[0].y);
  cairo_line_to (cr, triangle->v[1].x, triangle->v[1].y);

  if (vertices >= 2)
    cairo_line_to (cr, triangle->v[2].x, triangle->v[2].y);
}

/* Stroke the triangle but keep only the part outside its border. */
static void
triangle_stroke_outside (cairo_t *cr, const ScreenatorTriangle *triangle,
			 gint line_width)
{
  gdouble pad = line_width + 8.0;
  gdouble minx = MIN (triangle->v[0].x,
		      MIN (triangle->v[1].x, triangle->v[2].x));
  gdouble miny = MIN (triangle->v[0].y,
		      MIN (triangle->v[1].y, triangle->v[2].y));
  gdouble maxx = MAX (triangle->v[0].x,
		      MAX (triangle->v[1].x, triangle->v[2].x));
  gdouble maxy = MAX (triangle->v[0].y,
		      MAX (triangle->v[1].y, triangle->v[2].y));

  cairo_save (cr);
  cairo_new_path (cr);
  cairo_rectangle (cr, minx - pad, miny - pad,
		   maxx - minx + 2.0 * pad, maxy - miny + 2.0 * pad);
  triangle_build_path (cr, triangle);
  cairo_set_fill_rule (cr, CAIRO_FILL_RULE_EVEN_ODD);
  cairo_clip (cr);
  cairo_new_path (cr);
  triangle_build_path (cr, triangle);
  /* Only the outside half survives the clip. */
  cairo_set_line_width (cr, 2.0 * line_width);
  cairo_stroke (cr);
  cairo_restore (cr);
}


/* Draw the triangle with the current pen colour and, when shape filling is
 * on, the shape fill colour.  While it is being placed, only the lines fixed
 * by the clicks are drawn. */
void
draw_triangle (ScreenatorData *data, cairo_t *cr,
	       const ScreenatorTriangle *triangle, guint vertices)
{
  GdkRGBA color = data->pen_color;
  gint line_width = MAX (1, (gint) data->pen_width);

  if (!triangle)
    return;

  color.alpha = data->opacity;
  gdk_cairo_set_source_rgba (cr, &color);
  cairo_set_line_width (cr, line_width);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);

  if (vertices >= 2)
    {
      gdouble ax = triangle->v[1].x - triangle->v[0].x;
      gdouble ay = triangle->v[1].y - triangle->v[0].y;
      gdouble bx = triangle->v[2].x - triangle->v[0].x;
      gdouble by = triangle->v[2].y - triangle->v[0].y;
      gdouble area2 = fabs (ax * by - ay * bx);

      /* A collinear preview has no inside to clip against; draw its lines
       * once instead of stroking overlapping closed-path segments. */
      if (area2 < 1.0)
	{
	  triangle_build_partial_path (cr, triangle, 2);
	  cairo_stroke (cr);
	  return;
	}

      if (vertices >= 3 && data->shape_fill_enabled)
	{
	  GdkRGBA fill = data->shape_fill_color;

	  triangle_build_path (cr, triangle);

	  fill.alpha = data->opacity;
	  gdk_cairo_set_source_rgba (cr, &fill);
	  cairo_fill (cr);
	  gdk_cairo_set_source_rgba (cr, &color);
	}

      /* With two vertices placed the closing lines form a preview triangle. */
      triangle_stroke_outside (cr, triangle, line_width);
      return;
    }

  triangle_build_partial_path (cr, triangle, vertices);
  cairo_stroke (cr);
}


/* Bounding box of the triangle, padded for the stroke width and for the
 * vertex handles. */
void
triangle_get_bounds (const ScreenatorTriangle *triangle, gint pad,
		     GdkRectangle *bounds)
{
  gint minx, miny, maxx, maxy;
  guint i;

  if (!triangle)
    {
      bounds->x = bounds->y = bounds->width = bounds->height = 0;
      return;
    }

  minx = maxx = triangle->v[0].x;
  miny = maxy = triangle->v[0].y;

  for (i = 1; i < 3; i++)
    {
      minx = MIN (minx, triangle->v[i].x);
      miny = MIN (miny, triangle->v[i].y);
      maxx = MAX (maxx, triangle->v[i].x);
      maxy = MAX (maxy, triangle->v[i].y);
    }

  bounds->x = minx - pad;
  bounds->y = miny - pad;
  bounds->width = maxx - minx + 2 * pad;
  bounds->height = maxy - miny + 2 * pad;
}


/* Twice the signed area of the triangle; a collapsed triangle has none. */
static gdouble
triangle_double_area (const ScreenatorTriangle *triangle)
{
  gdouble ax = triangle->v[1].x - triangle->v[0].x;
  gdouble ay = triangle->v[1].y - triangle->v[0].y;
  gdouble bx = triangle->v[2].x - triangle->v[0].x;
  gdouble by = triangle->v[2].y - triangle->v[0].y;

  return fabs (ax * by - ay * bx);
}


/* Commit one editable triangle to the backbuffer.  A triangle whose vertices
 * were dragged onto one line is dropped without drawing anything. */
void
triangle_finish (ScreenatorData *data, ScreenatorDeviceData *devdata)
{
  GdkRectangle bounds;
  gint pad = (gint) data->pen_width * 2 + 64;

  if (!devdata || !devdata->triangle_active)
    return;

  triangle_get_bounds (&devdata->triangle, pad, &bounds);
  devdata->triangle_active = FALSE;
  devdata->triangle_drag = SCREENATOR_TRIANGLE_HANDLE_NONE;

  if (triangle_double_area (&devdata->triangle) >= 16.0)
    {
      cairo_t *cr;

      snap_undo_state (data);
      cr = cairo_create (data->backbuffer);
      draw_triangle (data, cr, &devdata->triangle, 3);
      cairo_destroy (cr);
      paper_record_triangle (data, &devdata->triangle);

      screenator_mark_modified (data);
      data->painted = 1;
    }

  if (data->win && bounds.width > 0 && bounds.height > 0)
    {
      screenator_paper_mark_ink (data, &bounds);
      screenator_invalidate_rect (data, &bounds);
    }
}


/* Commit every editable triangle, e.g. when painting mode ends or another
 * tool is chosen. */
void
triangle_finish_all (ScreenatorData *data)
{
  GHashTableIter it;
  gpointer value;

  if (!data->devdatatable)
    return;

  g_hash_table_iter_init (&it, data->devdatatable);
  while (g_hash_table_iter_next (&it, NULL, &value))
    triangle_finish (data, value);
}


/* A pixel this transparent is treated as empty canvas by the bucket.  The
 * limit is high enough to swallow the anti-aliased inner edge of a stroke but
 * still stops at its solid core. */
#define BUCKET_ALPHA_LIMIT 200

/* Tolerance for recolouring a region that is already painted. */
#define BUCKET_COLOR_TOLERANCE 48

typedef struct
{
  gint x;
  gint y;
} BucketSeed;

static gboolean
bucket_match (guint32 pixel, guint32 seed, gboolean seed_clear)
{
  guint32 a, r, g, b, sa, sr, sg, sb;

  if (seed_clear)
    return ((pixel >> 24) & 0xff) < BUCKET_ALPHA_LIMIT;

  a = (pixel >> 24) & 0xff;
  r = (pixel >> 16) & 0xff;
  g = (pixel >> 8) & 0xff;
  b = pixel & 0xff;
  sa = (seed >> 24) & 0xff;
  sr = (seed >> 16) & 0xff;
  sg = (seed >> 8) & 0xff;
  sb = seed & 0xff;

  return ABS ((gint) a - (gint) sa) <= BUCKET_COLOR_TOLERANCE &&
	 ABS ((gint) r - (gint) sr) <= BUCKET_COLOR_TOLERANCE &&
	 ABS ((gint) g - (gint) sg) <= BUCKET_COLOR_TOLERANCE &&
	 ABS ((gint) b - (gint) sb) <= BUCKET_COLOR_TOLERANCE;
}


/* Fill the enclosed region containing (x, y) with the shape fill colour.
 * A region that reaches the screen edge is treated as not closed and left
 * alone, so clicking outside a shape cannot flood the whole screen. */
gboolean
fill_bucket (ScreenatorData *data, gint x, gint y)
{
  cairo_surface_t *surface = data->backbuffer;
  GdkRGBA color;
  guint32 *pixels;
  guint8 *mask;
  GArray *stack;
  guint32 seed, fill_pixel;
  guint32 fa, fr, fg, fb;
  gboolean seed_clear, touches_edge = FALSE;
  gboolean erase;
  gint width, height, stride, row_pixels;
  gint minx, miny, maxx, maxy;
  guint i;

  if (!surface)
    return FALSE;

  width = cairo_image_surface_get_width (surface);
  height = cairo_image_surface_get_height (surface);
  stride = cairo_image_surface_get_stride (surface);

  if (x < 0 || y < 0 || x >= width || y >= height)
    return FALSE;

  /* None means no fill colour: the bucket erases the enclosed area instead of
   * filling it, so an area filled with a colour becomes transparent again. */
  erase = !data->shape_fill_enabled;

  color = data->shape_fill_color;
  color.alpha = data->opacity;

  if (erase)
    {
      /* The target pixel is fully transparent, so the flood matches the seed
       * colour and the matched pixels are cleared. */
      fa = fr = fg = fb = 0;
    }
  else
    {
      fa = (guint32) (CLAMP (color.alpha, 0.0, 1.0) * 255.0 + 0.5);
      if (fa == 0)
	return FALSE;

      fr = (guint32) (CLAMP (color.red, 0.0, 1.0) * fa + 0.5);
      fg = (guint32) (CLAMP (color.green, 0.0, 1.0) * fa + 0.5);
      fb = (guint32) (CLAMP (color.blue, 0.0, 1.0) * fa + 0.5);
    }
  fill_pixel = (fa << 24) | (fr << 16) | (fg << 8) | fb;

  cairo_surface_flush (surface);
  pixels = (guint32 *) cairo_image_surface_get_data (surface);
  if (!pixels)
    return FALSE;

  row_pixels = stride / 4;
  seed = pixels[(gsize) y * row_pixels + x];
  if (seed == fill_pixel)
    return FALSE;

  seed_clear = (((seed >> 24) & 0xff) == 0);

  mask = g_malloc0 ((gsize) width * height);
  stack = g_array_new (FALSE, FALSE, sizeof (BucketSeed));

  minx = width;
  miny = height;
  maxx = -1;
  maxy = -1;

  {
    BucketSeed start;

    start.x = x;
    start.y = y;
    g_array_append_val (stack, start);
  }

  while (stack->len > 0)
    {
      BucketSeed s = g_array_index (stack, BucketSeed, stack->len - 1);
      guint32 *row;
      gint left, right, i;

      g_array_set_size (stack, stack->len - 1);

      if (mask[(gsize) s.y * width + s.x])
	continue;

      row = pixels + (gsize) s.y * row_pixels;
      if (!bucket_match (row[s.x], seed, seed_clear))
	continue;

      left = s.x;
      while (left > 0 &&
	     !mask[(gsize) s.y * width + (left - 1)] &&
	     bucket_match (row[left - 1], seed, seed_clear))
	left--;

      right = s.x;
      while (right < width - 1 &&
	     !mask[(gsize) s.y * width + (right + 1)] &&
	     bucket_match (row[right + 1], seed, seed_clear))
	right++;

      for (i = left; i <= right; i++)
	mask[(gsize) s.y * width + i] = 1;

      if (left == 0 || right == width - 1 ||
	  s.y == 0 || s.y == height - 1)
	touches_edge = TRUE;

      minx = MIN (minx, left);
      maxx = MAX (maxx, right);
      miny = MIN (miny, s.y);
      maxy = MAX (maxy, s.y);

      /* Push the start of every matching run on the rows above and below. */
      for (i = left; i <= right; i++)
	{
	  gint ny;

	  for (ny = s.y - 1; ny <= s.y + 1; ny += 2)
	    {
	      gsize idx;
	      gboolean in_run;

	      if (ny < 0 || ny >= height)
		continue;

	      idx = (gsize) ny * width + i;
	      in_run = (i > left &&
			!mask[idx - 1] &&
			bucket_match (pixels[(gsize) ny * row_pixels + (i - 1)],
				      seed, seed_clear));

	      if (!mask[idx] && !in_run &&
		  bucket_match (pixels[(gsize) ny * row_pixels + i],
				seed, seed_clear))
		{
		  BucketSeed next;

		  next.x = i;
		  next.y = ny;
		  g_array_append_val (stack, next);
		}
	    }
	}
    }

  if (maxx < 0 || touches_edge)
    {
      g_array_free (stack, TRUE);
      g_free (mask);
      return FALSE;
    }

  /* Only an actual fill makes the vector layer incomplete.  A click on an
   * open or unchanged region must not discard the vector drawing.  Taking the
   * undo snapshot first also lets undoing the fill restore the vector layer. */
  snap_undo_state (data);

  for (i = 0; i < (guint) height; i++)
    {
      guint32 *row = pixels + (gsize) i * row_pixels;
      guint8 *row_mask = mask + (gsize) i * width;
      gint j;

      for (j = 0; j < width; j++)
	{
	  guint32 dst, da, dr, dg, db, ia, oa, or_, og, ob;

	  if (!row_mask[j])
	    continue;

	  if (erase)
	    {
	      row[j] = 0;
	      continue;
	    }

	  dst = row[j];
	  da = (dst >> 24) & 0xff;
	  dr = (dst >> 16) & 0xff;
	  dg = (dst >> 8) & 0xff;
	  db = dst & 0xff;

	  /* Source-over with premultiplied components.  Anti-aliased stroke
	   * pixels stay on top of the new fill. */
	  ia = 255 - fa;
	  oa = fa + (da * ia + 127) / 255;
	  or_ = fr + (dr * ia + 127) / 255;
	  og = fg + (dg * ia + 127) / 255;
	  ob = fb + (db * ia + 127) / 255;

	  row[j] = (oa << 24) | (or_ << 16) | (og << 8) | ob;
	}
    }

  g_array_free (stack, TRUE);
  g_free (mask);

  cairo_surface_mark_dirty_rectangle (surface,
				      minx, miny,
				      maxx - minx + 1, maxy - miny + 1);

  screenator_mark_modified (data);
  data->painted = 1;

  if (data->win)
    {
      GdkRectangle bounds;

      bounds.x = minx;
      bounds.y = miny;
      bounds.width = maxx - minx + 1;
      bounds.height = maxy - miny + 1;
      screenator_paper_mark_ink (data, &bounds);
      screenator_invalidate_rect (data, &bounds);
    }

  return TRUE;
}




/* Record one shape on every page that may intersect it.  The page-local
 * translation and clipping happen in paper_vector_context(). */
typedef void (*PaperRecordDrawFunc) (ScreenatorData *data, cairo_t *cr,
				     gpointer arg);

static void
paper_record_vector (ScreenatorData *data, PaperRecordDrawFunc draw,
		     gpointer arg)
{
  ScreenatorPaperDocument *doc;
  gboolean continuous;
  guint i;

  if (!data || data->paper == SCREENATOR_PAPER_NONE)
    return;

  doc = data->paper_docs[data->paper];
  if (!doc || !doc->pages)
    return;

  continuous = data->paper_continuous_scroll && doc->pdf_stack_height > 0;

  for (i = 0; i < doc->pages->len; i++)
    {
      ScreenatorPaperPage *page =
	&g_array_index (doc->pages, ScreenatorPaperPage, i);
      cairo_t *cr;

      if (!continuous && i != doc->page)
	continue;

      cr = paper_vector_context (data, doc, i, page);
      if (!cr)
	continue;

      draw (data, cr, arg);
      cairo_destroy (cr);
    }
}

static void
paper_record_line_cb (ScreenatorData *data, cairo_t *cr, gpointer arg)
{
  draw_line_shape (data, cr, (const ScreenatorLine *) arg);
}

static void
paper_record_frame_cb (ScreenatorData *data, cairo_t *cr, gpointer arg)
{
  draw_frame_shape (data, cr, (const ScreenatorFrameShape *) arg);
}

static void
paper_record_star_cb (ScreenatorData *data, cairo_t *cr, gpointer arg)
{
  draw_star (data, cr, (const ScreenatorStar *) arg);
}

static void
paper_record_triangle_cb (ScreenatorData *data, cairo_t *cr, gpointer arg)
{
  draw_triangle (data, cr, (const ScreenatorTriangle *) arg, 3);
}

static void
paper_record_spline_cb (ScreenatorData *data, cairo_t *cr, gpointer arg)
{
  draw_spline (data, cr, (GArray *) arg);
}

static void
paper_record_line_shape (ScreenatorData *data, const ScreenatorLine *line)
{
  paper_record_vector (data, paper_record_line_cb, (gpointer) line);
}

static void
paper_record_frame_shape (ScreenatorData *data,
			  const ScreenatorFrameShape *shape)
{
  paper_record_vector (data, paper_record_frame_cb, (gpointer) shape);
}

static void
paper_record_star (ScreenatorData *data, const ScreenatorStar *star)
{
  paper_record_vector (data, paper_record_star_cb, (gpointer) star);
}

static void
paper_record_triangle (ScreenatorData *data,
		       const ScreenatorTriangle *triangle)
{
  paper_record_vector (data, paper_record_triangle_cb, (gpointer) triangle);
}

static void
paper_record_spline (ScreenatorData *data, GArray *nodes)
{
  paper_record_vector (data, paper_record_spline_cb, nodes);
}

void
screenator_paper_record_spline (ScreenatorData *data, GArray *nodes)
{
  paper_record_spline (data, nodes);
}

/*
 * Functions for handling various (GTK+)-Events
 */


void main_do_event (GdkEventAny *event,
		    ScreenatorData  *data)
{
  if ((event->type == GDK_KEY_PRESS ||
       event->type == GDK_KEY_RELEASE) &&
      event->window == data->root)
    {
      guint keycode = ((GdkEventKey *) event)->hardware_keycode;
      guint i;

      for (i = 0; i < SCREENATOR_SHORTCUT_COUNT; i++)
	{
	  if (keycode && keycode == data->shortcuts[i].keycode)
	    {
	      /* Redirect the event to our main window, so that GTK+ does
	       * not throw it away (there is no GtkWidget for the root
	       * window). */
	      event->window = gtk_widget_get_window(data->win);
	      g_object_ref (gtk_widget_get_window(data->win));
	      break;
	    }
	}
    }

  gtk_main_do_event ((GdkEvent *) event);
}





static gboolean
on_main_window_delete (GtkWidget *widget, GdkEvent *event, gpointer user_data)
{
  (void) widget;
  (void) event;
  screenator_request_quit ((ScreenatorData *) user_data);
  return TRUE;
}

void setup_main_app (ScreenatorData *data, int argc, char ** argv)
{
  gboolean activate;

  if(getenv("GDK_CORE_DEVICE_EVENTS")) {
      g_printerr("GDK is set to not use the XInput extension, Screenator can not work this way.\n"
		 "Probably the GDK_CORE_DEVICE_EVENTS environment variable is set, try to start Screenator with this variable unset.\n");
      exit(1);
  }

  /*
    HOT KEYS
  */
  /* F9 is the global shortcut for showing and hiding the floating icon. */
  data->hot_keyval = DEFAULT_HOTKEY;
  data->hot_keycode = 0;

  /* COLOURS */
  g_free(data->white);
  g_free(data->black);
  g_free(data->red);
  data->white = g_malloc (sizeof (GdkRGBA));
  data->black = g_malloc (sizeof (GdkRGBA));
  data->red   = g_malloc (sizeof (GdkRGBA));
  gdk_rgba_parse(data->white, "#FFFFFF");
  gdk_rgba_parse(data->black, "#000000");
  gdk_rgba_parse(data->red, "#FF0000");

  /* The Marker uses the line colour with its own opacity and a fixed 32 px
   * width.  Its colour lives in ScreenatorData so the context stays valid
   * when the screen size changes and the contexts are recreated. */
  gdk_rgba_parse (&data->marker_color, "#FFFF00");
  data->marker_color.alpha = 0.40;


  /* 
     CURSORS
  */
  screenator_update_tool_cursors (data);

  /* Hand cursor shown while the paper is panned. */
  data->hand_cursor = gdk_cursor_new_from_name (data->display, "grab");
  if (!data->hand_cursor)
    data->hand_cursor = gdk_cursor_new_from_name (data->display, "hand2");


  /*
    DRAWING AREA
  */
  /* SHAPE SURFACE*/
  cairo_surface_destroy(data->backbuffer);
  data->backbuffer = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, data->width, data->height);
  
  /*
    UNDO STATE
  */
  data->undo_head = 0;
  data->undo_depth = 0;
  data->redo_depth = 0;
  paper_vector_undo_clear (data);
  int i;
  for (i = 0; i < SCREENATOR_MAX_UNDO; i++)
    {
      cairo_surface_destroy(data->undobuffer[i]);
      data->undobuffer[i] = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, data->width, data->height);
    }
  data->undo_history_initialized = TRUE;
  


  /* EVENTS */
  gtk_widget_add_events (data->win, SCREENATOR_WINDOW_EVENTS);
  g_signal_connect (data->win, "draw",
		    G_CALLBACK (on_expose), data);
  g_signal_connect (data->win,"configure_event",
		    G_CALLBACK (on_configure), data);
  g_signal_connect (data->win,"screen-changed",
		    G_CALLBACK (on_screen_changed), data);
  g_signal_connect (data->screen,"monitors_changed",
		    G_CALLBACK (on_monitors_changed), data);
  g_signal_connect (data->screen,"size-changed",
		    G_CALLBACK (on_monitors_changed), data);
  g_signal_connect (data->screen,"composited-changed",
		    G_CALLBACK (on_composited_changed), data);
  g_signal_connect (gdk_display_get_device_manager (data->display), "device-added",
                    G_CALLBACK (on_device_added), data);
  g_signal_connect (gdk_display_get_device_manager (data->display), "device-removed",
                    G_CALLBACK (on_device_removed), data);
  g_signal_connect (data->win, "motion_notify_event",
		    G_CALLBACK (on_motion), data);
  g_signal_connect (data->win, "button_press_event", 
		    G_CALLBACK (on_buttonpress), data);
  g_signal_connect (data->win, "button_release_event",
		    G_CALLBACK (on_buttonrelease), data);
  g_signal_connect (data->win, "scroll_event",
		    G_CALLBACK (on_scroll), data);
  /* disconnect previously defined selection handlers */
  g_signal_handlers_disconnect_by_func (data->win, 
					G_CALLBACK (on_clientapp_selection_get),
					data);
  g_signal_handlers_disconnect_by_func (data->win, 
					G_CALLBACK (on_clientapp_selection_received),
					data);
  /* and re-connect them to mainapp functions */
  g_signal_connect (data->win, "selection_get",
		    G_CALLBACK (on_mainapp_selection_get), data);
  g_signal_connect (data->win, "selection_received",
		    G_CALLBACK (on_mainapp_selection_received), data);


  /* The initial shape also depends on the saved paper style. */
  update_window_shape (data);
  

  /* reset settings from client setup */
  gtk_selection_remove_all (data->win);
  gtk_selection_owner_set (data->win, GA_CONTROL, GDK_CURRENT_TIME);

  gtk_selection_add_target (data->win, GA_CONTROL, GA_STATUS, 0);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_QUIT, 1);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_ACTIVATE, 2);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_DEACTIVATE, 3);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_TOGGLE, 4);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_TOGGLEICON, 10);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_VISIBILITY, 5);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_CLEAR, 6);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_RELOAD, 7);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_UNDO, 8);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_REDO, 9);
  gtk_selection_add_target (data->win, GA_CONTROL, GA_OPENPDF, 11);


 

  /*
   * Parse Config file
   */
  data->tool_config = g_hash_table_new (g_str_hash, g_str_equal);
  parse_config (data);
  g_hash_table_foreach (data->tool_config, parse_print_help, NULL);

  /*
    parse key file
  */
  read_keyfile(data);
  /* Cursor objects are first created before settings are loaded.  Rebuild
   * them now so the saved dot size and initial colours take effect at launch. */
  screenator_update_tool_cursors (data);

  /* Start on the desktop with Plain selected. Keep the remembered PDF and
   * paper documents so their pages and paper-size settings remain available. */
  data->paper_selected = SCREENATOR_PAPER_PLAIN;
  data->paper = SCREENATOR_PAPER_NONE;

  /* The saved paper type changes how much of the window is visible. */
  update_window_shape (data);

  /*
    parse cmdline
  */
  activate = app_parse_args (argc, argv, data);

  /* The eraser width is only known after the config file and the command
   * line have been read, so build the cursor here.  Creating it earlier
   * would use the zero-initialised width and give a tiny cursor. */
  update_eraser_cursor (data);

  /* 
     FIND HOTKEY KEYCODE 
  */
  if (data->hot_keyval)
    {
      GdkKeymap    *keymap;
      GdkKeymapKey *keys;
      gint          n_keys;
      guint         keyval;

      if (strlen (data->hot_keyval) > 0 &&
          strcasecmp (data->hot_keyval, "none") != 0)
        {
          keymap = gdk_keymap_get_for_display (data->display);
          keyval = gdk_keyval_from_name (data->hot_keyval);

          if (!keyval || !gdk_keymap_get_entries_for_keyval (keymap, keyval,
                                                             &keys, &n_keys))
            {
              g_printerr ("cannot find the key \"%s\"\n", data->hot_keyval);
              exit (1);
            }

          data->hot_keycode = keys[0].keycode;
          g_free (keys);
        }
    }



  /* 
     INPUT DEVICES
  */
  data->devdatatable = g_hash_table_new(NULL, NULL);
  setup_input_devices (data);

  update_paper_shortcuts (data, data->paper != SCREENATOR_PAPER_NONE);



  gtk_widget_show_all (data->win);

  /* Restore the drawings saved when Screenator last quit. */
  data->painted = load_annotations (data) ? 1 : 0;
  if (data->painted)
    update_window_shape (data);

  /* Start with Toggle Visibility on, even when no annotations were restored. */
  show_window (data);

  data->timeout_id = g_timeout_add (20, reshape, data);
 
  data->modified = 0;

  data->default_pen = paint_context_new (data, SCREENATOR_PEN,
					 data->red, 7, 0, 1);
  data->default_eraser = paint_context_new (data, SCREENATOR_ERASER,
					    data->red, data->eraser_width, 0, 1);
  data->default_text = paint_context_new (data, SCREENATOR_TEXT,
					  data->red, 7, 0, 1);
  data->default_shape = paint_context_new (data, SCREENATOR_SHAPE,
					   data->red, 7, 0, 1);
  data->default_marker = paint_context_new (data, SCREENATOR_PEN,
					    &data->marker_color, 32, 0, 32);

  /* Apply the saved (or command line) pen settings and restore the tool
   * that was selected from the icon menu before the last quit. */
  apply_pen_settings (data);

  /* Screenator always starts with no drawing tool active: the Cursor tool is
   * selected in the toolbar until the user chooses a tool.  A tool that was
   * selected when the application last quit must not look active on launch
   * before it has actually been activated. */
  data->pen_tool = 0;
  data->forced_context = NULL;

  gdk_event_handler_set ((GdkEventFunc) main_do_event, data, NULL);
  gtk_key_snooper_install (snoop_key_press, data);

  if (activate && !data->start_paper)
    acquire_grab (data, NULL); /* grab all */

  /* 
     TRAY ICON
  */
  data->trayicon = app_indicator_new (PACKAGE_NAME,
				      "screenator",
				      APP_INDICATOR_CATEGORY_APPLICATION_STATUS);

  /* Use the packaged icon file when available: the theme name alone fails
   * for the AppImage and for unpacked builds. */
  set_tray_icon (data);

  app_indicator_set_status (data->trayicon, APP_INDICATOR_STATUS_ACTIVE);

  /* The tray icon shows the same menu as the floating icon. */
  refresh_tray_menu (data);

  /* The normal, managed Paper window used instead of the overlay. */
  screenator_create_paper_window (data);

  /* movable on-screen icon */
  create_icon_window (data);

  /* A PDF passed on the command line opens directly in Paper Drawing. */
  if (data->start_paper)
    screenator_enter_paper_drawing (data, SCREENATOR_PAPER_PDF);
}


void parse_print_help (gpointer key, gpointer value, gpointer user_data)
{
  paint_context_print ((gchar *) key, (ScreenatorPaintContext *) value);
}


int app_parse_args (int argc, char **argv, ScreenatorData *data)
{
   gint      i;
   gchar    *arg;
   gboolean  wrong_arg = FALSE;
   gboolean  activate = FALSE;

   for (i=1; i < argc ; i++)
     {
       arg = argv[i];
       if (strcmp (arg, "-a") == 0 ||
           strcmp (arg, "--active") == 0)
         {
           activate = TRUE;
         }
       else if (strcmp (arg, "-d") == 0 ||
                strcmp (arg, "--debug") == 0)
         {
           data->debug = 1;
         }
       else if (strcmp (arg, "-k") == 0 ||
                strcmp (arg, "--key") == 0)
         {
           if (i+1 < argc)
             {
               data->hot_keyval = argv[i+1];
               data->hot_keycode = 0;
               i++;
             }
           else
             {
               g_printerr ("-k requires an Key-Name as argument\n");
               wrong_arg = TRUE;
             }
         }
       else if (strcmp (arg, "-K") == 0 ||
                strcmp (arg, "--keycode") == 0)
         {
           if (i+1 < argc && atoi (argv[i+1]) > 0)
             {
               data->hot_keyval = NULL;
               data->hot_keycode = atoi (argv[i+1]);
               i++;
             }
           else
             {
               g_printerr ("-K requires an keycode > 0 as argument\n");
               wrong_arg = TRUE;
             }
         }
      else if (strcmp (arg, "-o") == 0 ||
                strcmp (arg, "--opacity") == 0)
         {
           if (i+1 < argc && strtod (argv[i+1], NULL) >= 0.0 && strtod (argv[i+1], NULL) <= 1.0)
             {
               data->opacity = strtod (argv[i+1], NULL);
               g_printerr ("Opacity set to: %.2f\n", data->opacity);
               i++;
             }
           else
             {
               g_printerr ("-o requires an opacity >=0 and <=1 as argument\n");
               wrong_arg = TRUE;
             }
         }
       else if (strcmp (arg, "-V") == 0 ||
		strcmp (arg, "--version") == 0)
         {
	     g_print("Screenator " VERSION "\n");
	     exit(0);
         }
       else
         {
           const gchar *extension = strrchr (arg, '.');

           if (extension && g_ascii_strcasecmp (extension, ".pdf") == 0)
             {
               gchar *path;

               if (g_str_has_prefix (arg, "file://"))
                 path = g_filename_from_uri (arg, NULL, NULL);
               else
                 path = g_strdup (arg);

               if (path && g_file_test (path, G_FILE_TEST_IS_REGULAR))
                 {
                   gchar *canonical = g_canonicalize_filename (path, NULL);

                   g_free (data->paper_pdf_path);
                   data->paper_pdf_path = canonical;
                   data->paper_selected = SCREENATOR_PAPER_PDF;
                   data->start_paper = TRUE;
                   activate = FALSE;
                 }
               else
                 {
                   g_printerr ("Could not open PDF file: \"%s\"\n", arg);
                   wrong_arg = TRUE;
                 }

               g_free (path);
             }
           else
             {
               g_printerr ("Unknown Option for Screenator startup: \"%s\"\n", arg);
               wrong_arg = TRUE;
             }
         }

       if (wrong_arg)
         {
           g_printerr ("Please see the Screenator manpage for the correct usage\n");
           exit (1);
         }
     }

   return activate;
}


/*
 * Tray menu
 *
 * The tray icon shows exactly the same menu as the floating icon.
 */

void
refresh_tray_menu (ScreenatorData *data)
{
  GtkWidget *menu;

  if (!data->trayicon)
    return;

  menu = build_icon_menu (data);
  gtk_widget_show_all (menu);
  app_indicator_set_menu (data->trayicon, GTK_MENU (menu));

  /* The indicator does not take ownership of the menu. */
  if (data->tray_menu)
    gtk_widget_destroy (data->tray_menu);
  data->tray_menu = menu;
}


/*
 * Main programs
 */

int main_client (int argc, char **argv, ScreenatorData *data)
{
   GdkAtom   action = GDK_NONE;
   gint      i;
   gchar    *arg;
   gboolean  wrong_arg = FALSE;

   for (i=1; i < argc ; i++)
     {
       arg = argv[i];
       action = GDK_NONE;
       if (strcmp (arg, "-d") == 0 ||
           strcmp (arg, "--debug") == 0)
         {
           data->debug = 1;
         }
       else if (strcmp (arg, "-t") == 0 ||
           strcmp (arg, "--toggle") == 0)
         {
           action = GA_TOGGLE;
           if (i+1 < argc && argv[i+1][0] != '-') /* there is an id supplied */
             {
               data->clientdata  = argv[i+1];
               ++i;
             }
           else
             data->clientdata = "-1"; /* default to grab all */
         }
       else if (strcmp (arg, "--toggle-icon") == 0)
         {
           action = GA_TOGGLEICON;
         }
       else if (strcmp (arg, "-v") == 0 ||
                strcmp (arg, "--visibility") == 0)
         {
           action = GA_VISIBILITY;
         }
       else if (strcmp (arg, "-q") == 0 ||
                strcmp (arg, "--quit") == 0)
         {
           action = GA_QUIT;
         }
       else if (strcmp (arg, "-c") == 0 ||
                strcmp (arg, "--clear") == 0)
         {
           action = GA_CLEAR;
         }
       else if (strcmp (arg, "-r") == 0 ||
                strcmp (arg, "--reload") == 0)
         {
           action = GA_RELOAD;
         }
       else if (strcmp (arg, "-z") == 0 ||
                strcmp (arg, "--undo") == 0)
         {
           action = GA_UNDO;
         }
       else if (strcmp (arg, "-y") == 0 ||
                strcmp (arg, "--redo") == 0)
         {
           action = GA_REDO;
         }
       else if (strcmp (arg, "-V") == 0 ||
                strcmp (arg, "--version") == 0)
         {
           g_print ("Screenator " VERSION "\n");
           return 0;
         }
       else
         {
           const gchar *extension = strrchr (arg, '.');

           if (extension && g_ascii_strcasecmp (extension, ".pdf") == 0)
             {
               gchar *path = g_str_has_prefix (arg, "file://")
                 ? g_filename_from_uri (arg, NULL, NULL)
                 : g_strdup (arg);
               gchar *handoff =
                 g_build_filename (g_get_user_runtime_dir (),
                                   "screenator-open-pdf", NULL);

               if (path && g_file_test (path, G_FILE_TEST_IS_REGULAR) &&
                   g_file_set_contents (handoff, path, -1, NULL))
                 action = GA_OPENPDF;
               else
                 wrong_arg = TRUE;

               g_free (handoff);
               g_free (path);
             }
           else
             {
               g_printerr ("Unknown Option to control a running Screenator process: \"%s\"\n", arg);
               wrong_arg = TRUE;
             }
         }

       if (!wrong_arg && action != GDK_NONE)
         {
           gtk_selection_convert (data->win, GA_CONTROL,
                                  action, GDK_CURRENT_TIME);
           gtk_main ();  /* Wait for the response */
         }
       else if(wrong_arg)
         {
           g_printerr ("Please see the Screenator manpage for the correct usage\n");
           return 1;
         }
     }

   if (argc <= 1)
     g_printerr ("Screenator is already running.\n");

   return 0;
}

int main (int argc, char **argv)
{
  ScreenatorData *data;

  /*
      we run okay under XWayland, but not native Wayland
  */
  gdk_set_allowed_backends ("x11");

  /* Use the desktop's own file chooser (KDE, GNOME, ...) through the XDG
   * desktop portal.  Do not override a value the user already set. */
  g_setenv ("GTK_USE_PORTAL", "1", FALSE);

  gtk_init (&argc, &argv);
  data = g_malloc0(sizeof (ScreenatorData));

  /* 
     init basic stuff
  */
  data->display = gdk_display_get_default ();
  data->screen = gdk_display_get_default_screen (data->display);
  data->xinerama = gdk_screen_get_n_monitors (data->screen) > 1;
  data->composited = gdk_screen_is_composited (data->screen);
  data->root = gdk_screen_get_root_window (data->screen);
  data->width = gdk_screen_get_width (data->screen);
  data->height = gdk_screen_get_height (data->screen);
  data->opacity = DEFAULT_OPACITY;
  data->pen_width = KEY_DFLT_PEN_WIDTH;
  gdk_rgba_parse (&data->pen_color, KEY_DFLT_PEN_COLOR);
  data->pen_tool = 0;
  data->icon_size = KEY_DFLT_ICON_SIZE;

  /*
    init our window
  */
  data->win = gtk_window_new (GTK_WINDOW_POPUP);
  // this trys to set an alpha channel
  on_screen_changed(data->win, NULL, data);

  gtk_window_fullscreen(GTK_WINDOW(data->win));
  gtk_window_set_skip_taskbar_hint(GTK_WINDOW(data->win), TRUE);
  gtk_widget_set_app_paintable (data->win, TRUE);
  gtk_window_set_decorated (GTK_WINDOW (data->win), FALSE);

  gtk_widget_set_size_request (GTK_WIDGET (data->win), data->width, data->height-1);

  gtk_widget_add_events (data->win, SCREENATOR_WINDOW_EVENTS);

  g_signal_connect (data->win, "delete-event",
		    G_CALLBACK (on_main_window_delete), data);
  g_signal_connect (data->win, "destroy", gtk_main_quit, NULL);
  /* the selection event handlers will be overwritten if we become a mainapp */
  g_signal_connect (data->win, "selection_received", 
		    G_CALLBACK (on_clientapp_selection_received), data);
  g_signal_connect (data->win, "selection_get",
		    G_CALLBACK (on_clientapp_selection_get), data);
  
  gtk_widget_realize (data->win);

  // try to set transparent for input
  cairo_region_t* r =  cairo_region_create();
  gtk_widget_input_shape_combine_region(data->win, r);
  cairo_region_destroy(r);

  gtk_selection_owner_set (data->win, GA_DATA, GDK_CURRENT_TIME);
  gtk_selection_add_target (data->win, GA_DATA, GA_TOGGLEDATA, 1007);



  /* Try to get a status message. If there is a response screenator
   * is already active.
   */

  gtk_selection_convert (data->win, GA_CONTROL, GA_STATUS,
                         GDK_CURRENT_TIME);
  gtk_main ();  /* Wait for the response */

  if (data->client)
    return main_client (argc, argv, data);

  /* Main application */
  setup_main_app (data, argc, argv);
  gtk_main ();
  shutdown_input_devices(data);
  if (data->save_annotations_on_exit)
    save_annotations (data);
  else
    remove_saved_annotations ();
  write_keyfile(data); // save keyfile config
  g_free (data);
  return 0;
}

void indicate_active(ScreenatorData *data, gboolean YESNO)
{
    /* During startup the input devices are set up before the tray icon is
     * created, so this can be called while there is no indicator yet. */
    data->force_active_icon = YESNO;
    set_tray_icon (data);

    update_icon_image (data);
}
