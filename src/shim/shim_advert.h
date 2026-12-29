/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_advert.h -- cluster geometry, view-area classifier & clamping,
 *                  Seam 1 (AirPlayInfoArrayAddScreenDisplay), and
 *                  Seam 3 (AirPlayCopyServerInfo).
 * ==========================================================================*/
#ifndef MIB3_SHIM_ADVERT_H
#define MIB3_SHIM_ADVERT_H

#include "shim_platform.h"

#define MILLIMETRES_PER_SCALE_UNIT 153
#define WIDE_CLASS_WIDTH           660
#define CENTRED_CLASS_HEIGHT       383
#define ETA_CLASS_HEIGHT           202
#define REFERENCE_DENSITY          670    /* pixels per mm * 1000 at 1x */
#define DEFAULT_CLUSTER_SCENE      "maps:/car/instrumentcluster/map"

typedef struct {
    int widthInPixels;
    int heightInPixels;
    int widthInMillimetres;
    int heightInMillimetres;
} clusterGeometry;

typedef struct {
    int originX, originY, width, height;
    int safeOriginX, safeOriginY, safeWidth, safeHeight;
} viewAreaRectangle;

/* Pure geometry & view-area functions (directly unit-tested on host) */
void resolve_cluster_geometry(clusterGeometry *geometry);
int  classifier_scale_milli(int pixelWidth, int millimetreWidth);
int  wide_class_width_threshold(int pixelWidth, int millimetreWidth);
int  centred_class_height_threshold(int pixelWidth, int millimetreWidth);
int  eta_class_height_threshold(int pixelWidth, int millimetreWidth);
int  classify_safe_area(int safeWidth, int safeHeight,
                        int pixelWidth, int millimetreWidth);
int  clamp_rectangle_into_frame(viewAreaRectangle *rectangle,
                                int frameWidth, int frameHeight);
void preset_rectangle_for_layout(int layoutIndex, int pixelWidth, int pixelHeight,
                                 viewAreaRectangle *rectangle);
int  parse_rectangle_setting(const char *text, viewAreaRectangle *rectangle);
int  declared_view_area_count(void);

/* Shared advertisement state read/updated by commands & receiver */
int         shim_advert_was_advertised(void);
void        shim_advert_get_display_id(char *outBuf, unsigned long outCap);
void        shim_advert_get_scene_address(char *outBuf, unsigned long outCap);
void        shim_advert_set_scene_address(const char *address);
int         shim_advert_current_view_area(void);
void        shim_advert_set_current_view_area(int areaIndex);

#endif /* MIB3_SHIM_ADVERT_H */
