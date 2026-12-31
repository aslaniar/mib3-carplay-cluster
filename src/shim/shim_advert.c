/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_advert.c -- cluster geometry, view-area classifier & builder,
 *                  Seam 1 (AirPlayInfoArrayAddScreenDisplay),
 *                  Seam 3 (AirPlayCopyServerInfo), and
 *                  Seam 5 (AirPlayReceiverSessionSetNightMode).
 * ==========================================================================*/
#include "shim_advert.h"
#include "shim_cf.h"
#include "shim_commands.h"
#include "shim_config.h"
#include "shim_log.h"

static volatile int advert_state_lock = 0;
static char cluster_display_identifier[64];
static char cluster_scene_address[160];
static volatile int cluster_was_advertised = 0;
static volatile int current_view_area_index = 0;

static void copy_bounded(char *dst, unsigned long cap, const char *src)
{
    unsigned long i = 0;
    if (!dst || cap == 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

int shim_advert_was_advertised(void)
{
    return __atomic_load_n(&cluster_was_advertised, __ATOMIC_ACQUIRE);
}

void shim_advert_get_display_id(char *outBuf, unsigned long outCap)
{
    shim_spin_lock(&advert_state_lock);
    copy_bounded(outBuf, outCap, cluster_display_identifier);
    shim_spin_unlock(&advert_state_lock);
}

void shim_advert_get_scene_address(char *outBuf, unsigned long outCap)
{
    char configured[160];
    if (shim_config_get("MIB3_SHIM_URL", configured, sizeof(configured)) && configured[0]) {
        copy_bounded(outBuf, outCap, configured);
        return;
    }
    shim_spin_lock(&advert_state_lock);
    copy_bounded(outBuf, outCap,
                 cluster_scene_address[0] ? cluster_scene_address : DEFAULT_CLUSTER_SCENE);
    shim_spin_unlock(&advert_state_lock);
}

void shim_advert_set_scene_address(const char *address)
{
    shim_spin_lock(&advert_state_lock);
    copy_bounded(cluster_scene_address, sizeof(cluster_scene_address),
                 (address && address[0]) ? address : DEFAULT_CLUSTER_SCENE);
    shim_spin_unlock(&advert_state_lock);
}

int shim_advert_current_view_area(void)
{
    return __atomic_load_n(&current_view_area_index, __ATOMIC_ACQUIRE);
}

void shim_advert_set_current_view_area(int areaIndex)
{
    __atomic_store_n(&current_view_area_index, areaIndex, __ATOMIC_RELEASE);
}

/* ---- cluster geometry ---------------------------------------------------- */
static int round_up_to_multiple_of_eight(int value)
{
    if (value < 8) return 8;
    return (value + 7) & ~7;
}

void resolve_cluster_geometry(clusterGeometry *geometry)
{
    long scalePercent = (long)shim_config_number("MIB3_SHIM_SCALE", 100);
    long pixelWidth   = (long)shim_config_number("MIB3_SHIM_W", 1280);
    long pixelHeight  = (long)shim_config_number("MIB3_SHIM_H", 480);
    long millimetreWidth;
    long millimetreHeight;
    char explicitHeight[32];
    int heightWasGiven;

    if (scalePercent <= 0) scalePercent = 100;
    if (scalePercent < 25) scalePercent = 25;
    if (scalePercent > 400) scalePercent = 400;

    if (scalePercent != 100) {
        pixelWidth  = pixelWidth  * scalePercent / 100;
        pixelHeight = pixelHeight * scalePercent / 100;
    }
    geometry->widthInPixels  = round_up_to_multiple_of_eight((int)pixelWidth);
    geometry->heightInPixels = round_up_to_multiple_of_eight((int)pixelHeight);
    if (geometry->widthInPixels  > 8192) geometry->widthInPixels  = 8192;
    if (geometry->heightInPixels > 8192) geometry->heightInPixels = 8192;

    millimetreWidth = (long)shim_config_number("MIB3_SHIM_CWPHY", 292);
    heightWasGiven = shim_config_get("MIB3_SHIM_CHPHY", explicitHeight, sizeof(explicitHeight))
                  && explicitHeight[0] != '\0';
    millimetreHeight = heightWasGiven ? (long)shim_config_number("MIB3_SHIM_CHPHY", 110) : 0;

    if (shim_config_flag("MIB3_SHIM_SCALE_PHY", 0)) {
        millimetreWidth = millimetreWidth * scalePercent / 100;
        if (heightWasGiven) millimetreHeight = millimetreHeight * scalePercent / 100;
    }
    if (millimetreWidth < 10)   millimetreWidth = 10;
    if (millimetreWidth > 4000) millimetreWidth = 4000;

    /* keep the advertised aspect ratio honest when no height was pinned */
    if (!heightWasGiven)
        millimetreHeight = (millimetreWidth * (long)geometry->heightInPixels
                            + (long)geometry->widthInPixels / 2)
                           / (long)geometry->widthInPixels;
    if (millimetreHeight < 10)   millimetreHeight = 10;
    if (millimetreHeight > 4000) millimetreHeight = 4000;

    geometry->widthInMillimetres  = (int)millimetreWidth;
    geometry->heightInMillimetres = (int)millimetreHeight;
}

/* ---- view-area classifier & clamping ------------------------------------- */
int classifier_scale_milli(int pixelWidth, int millimetreWidth)
{
    if (millimetreWidth < 50 || millimetreWidth > 2000) millimetreWidth = 292;
    if (pixelWidth < 100) pixelWidth = 1280;
    return (int)((MILLIMETRES_PER_SCALE_UNIT * (long)pixelWidth) / (long)millimetreWidth);
}

int wide_class_width_threshold(int pixelWidth, int millimetreWidth)
{
    return (int)((WIDE_CLASS_WIDTH * (long)classifier_scale_milli(pixelWidth, millimetreWidth))
                 / 1000L);
}

int centred_class_height_threshold(int pixelWidth, int millimetreWidth)
{
    return (int)((CENTRED_CLASS_HEIGHT * (long)classifier_scale_milli(pixelWidth, millimetreWidth))
                 / 1000L) + 1;
}

int eta_class_height_threshold(int pixelWidth, int millimetreWidth)
{
    return (int)((ETA_CLASS_HEIGHT * (long)classifier_scale_milli(pixelWidth, millimetreWidth))
                 / REFERENCE_DENSITY);
}

/* 0 = blank cluster, 1 = centred card, 2 = wide column */
int classify_safe_area(int safeWidth, int safeHeight,
                       int pixelWidth, int millimetreWidth)
{
    if (safeWidth <= 0 || safeHeight <= 0) return 0;
    if (safeWidth >= wide_class_width_threshold(pixelWidth, millimetreWidth)) return 2;
    if (safeHeight > centred_class_height_threshold(pixelWidth, millimetreWidth)) return 1;
    return 0;
}

int clamp_rectangle_into_frame(viewAreaRectangle *rectangle,
                               int frameWidth, int frameHeight)
{
    int wasClamped = 0;

    if (rectangle->width <= 0 || rectangle->width > frameWidth) {
        rectangle->width = frameWidth; wasClamped = 1;
    }
    if (rectangle->height <= 0 || rectangle->height > frameHeight) {
        rectangle->height = frameHeight; wasClamped = 1;
    }
    if (rectangle->originX < 0 || rectangle->originX + rectangle->width > frameWidth) {
        rectangle->originX = 0; rectangle->width = frameWidth; wasClamped = 1;
    }
    if (rectangle->originY < 0 || rectangle->originY + rectangle->height > frameHeight) {
        rectangle->originY = 0; rectangle->height = frameHeight; wasClamped = 1;
    }
    if (rectangle->safeWidth <= 0)  { rectangle->safeWidth = rectangle->width;   wasClamped = 1; }
    if (rectangle->safeHeight <= 0) { rectangle->safeHeight = rectangle->height; wasClamped = 1; }
    if (rectangle->safeOriginX < 0) { rectangle->safeOriginX = rectangle->originX; wasClamped = 1; }
    if (rectangle->safeOriginY < 0) { rectangle->safeOriginY = rectangle->originY; wasClamped = 1; }

    if (rectangle->safeOriginX < rectangle->originX) {
        rectangle->safeOriginX = rectangle->originX;
        wasClamped = 1;
    }
    if (rectangle->safeOriginY < rectangle->originY) {
        rectangle->safeOriginY = rectangle->originY;
        wasClamped = 1;
    }
    if (rectangle->safeOriginX + rectangle->safeWidth > rectangle->originX + rectangle->width) {
        rectangle->safeWidth = rectangle->originX + rectangle->width - rectangle->safeOriginX;
        wasClamped = 1;
    }
    if (rectangle->safeOriginY + rectangle->safeHeight > rectangle->originY + rectangle->height) {
        rectangle->safeHeight = rectangle->originY + rectangle->height - rectangle->safeOriginY;
        wasClamped = 1;
    }

    if (rectangle->safeWidth  < 8) { rectangle->safeWidth  = 8; wasClamped = 1; }
    if (rectangle->safeHeight < 8) { rectangle->safeHeight = 8; wasClamped = 1; }
    return wasClamped;
}

void preset_rectangle_for_layout(int layoutIndex, int pixelWidth, int pixelHeight,
                                 viewAreaRectangle *rectangle)
{
    clusterGeometry geometry;
    int wideThreshold;

    resolve_cluster_geometry(&geometry);
    wideThreshold = wide_class_width_threshold(pixelWidth, geometry.widthInMillimetres);

    /* the visible frame stays the whole panel; shrinking it gets rejected */
    rectangle->originX = 0;
    rectangle->originY = 0;
    rectangle->width   = pixelWidth;
    rectangle->height  = pixelHeight;

    if (layoutIndex == 0) {
        int safeWidth  = pixelWidth * 5 / 8;
        int safeHeight = pixelHeight * 7 / 12;
        if (safeWidth  < wideThreshold + wideThreshold / 3) safeWidth = wideThreshold + wideThreshold / 3;
        if (safeHeight < pixelHeight * 242 / 480)           safeHeight = pixelHeight * 242 / 480;
        if (safeWidth  > pixelWidth)  safeWidth  = pixelWidth;
        if (safeHeight > pixelHeight) safeHeight = pixelHeight;
        rectangle->safeWidth  = safeWidth;
        rectangle->safeHeight = safeHeight;
        rectangle->safeOriginX = (pixelWidth  - safeWidth)  / 2;
        rectangle->safeOriginY = (pixelHeight - safeHeight) / 2;
    } else if (layoutIndex == 1) {
        rectangle->safeWidth  = pixelWidth  * 397 / 1280;
        rectangle->safeHeight = pixelHeight * 375 / 480;
        rectangle->safeOriginX = pixelWidth  * 439 / 1280;
        rectangle->safeOriginY = pixelHeight * 50  / 480;
        if (rectangle->safeWidth  < pixelWidth  * 165 / 1280) rectangle->safeWidth  = pixelWidth  * 165 / 1280;
        if (rectangle->safeHeight < pixelHeight * 253 / 480)  rectangle->safeHeight = pixelHeight * 253 / 480;
    } else {
        int safeWidth  = pixelWidth * 47 / 100;
        int safeHeight = pixelHeight * 62 / 100;
        if (safeWidth  < wideThreshold + wideThreshold / 3) safeWidth = wideThreshold + wideThreshold / 3;
        if (safeHeight < pixelHeight * 242 / 480)           safeHeight = pixelHeight * 242 / 480;
        if (safeWidth  > pixelWidth)  safeWidth  = pixelWidth;
        if (safeHeight > pixelHeight) safeHeight = pixelHeight;
        rectangle->safeWidth  = safeWidth;
        rectangle->safeHeight = safeHeight;
        rectangle->safeOriginX = pixelWidth / 20;
        rectangle->safeOriginY = (pixelHeight - safeHeight) / 2;
    }
}

int parse_rectangle_setting(const char *text, viewAreaRectangle *rectangle)
{
    int values[8];
    int valueCount = 0;
    int sawAnyDigit = 0;

    if (!text || !rectangle) return 0;
    for (;;) {
        while (*text == ' ' || *text == '\t' || *text == ',') text++;
        if (*text < '0' || *text > '9') break;
        {
            int parsed = 0;
            while (*text >= '0' && *text <= '9') { parsed = parsed * 10 + (*text - '0'); text++; }
            values[valueCount++] = parsed;
            sawAnyDigit = 1;
        }
        if (valueCount >= 8) break;
    }
    if (valueCount < 4 || !sawAnyDigit) return 0;

    rectangle->originX = values[0];
    rectangle->originY = values[1];
    rectangle->width   = values[2];
    rectangle->height  = values[3];
    if (valueCount >= 8) {
        rectangle->safeOriginX = values[4];
        rectangle->safeOriginY = values[5];
        rectangle->safeWidth   = values[6];
        rectangle->safeHeight  = values[7];
    } else {
        rectangle->safeOriginX = rectangle->originX;
        rectangle->safeOriginY = rectangle->originY;
        rectangle->safeWidth   = rectangle->width;
        rectangle->safeHeight  = rectangle->height;
    }
    return 1;
}

int declared_view_area_count(void)
{
    long count = (long)shim_config_number("MIB3_SHIM_VA_COUNT", 3);
    if (count < 1) count = 1;
    if (count > 8) count = 8;
    return (int)count;
}

static viewAreaRectangle rectangle_for_area_index(int areaIndex, int pixelWidth, int pixelHeight)
{
    char settingName[24];
    char sourceText[128];
    const char *settingPrefix = "MIB3_SHIM_VA";
    viewAreaRectangle rectangle;
    int nameLength = 0;

    while (*settingPrefix && nameLength < (int)sizeof(settingName) - 3)
        settingName[nameLength++] = *settingPrefix++;
    settingName[nameLength++] = (char)('0' + (areaIndex % 10));
    settingName[nameLength] = '\0';

    if (!(shim_config_get(settingName, sourceText, sizeof(sourceText))
          && sourceText[0] && parse_rectangle_setting(sourceText, &rectangle))) {
        preset_rectangle_for_layout(areaIndex, pixelWidth, pixelHeight, &rectangle);
    }
    if (clamp_rectangle_into_frame(&rectangle, pixelWidth, pixelHeight)) {
        log_number("view-areas", "rectangle clamped for area", (word64)areaIndex, 0);
    }
    return rectangle;
}

static mutableCoreFoundationDictionary build_area_dictionary(const viewAreaRectangle *rectangle)
{
    mutableCoreFoundationDictionary area;
    mutableCoreFoundationDictionary safeArea;

    if (!create_dictionary || !dictionary_key_callbacks || !dictionary_value_callbacks) return 0;

    area     = create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
    safeArea = create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
    if (!area || !safeArea) {
        if (release_object) { if (safeArea) release_object(safeArea); if (area) release_object(area); }
        return 0;
    }

    dictionary_put_integer(area, "widthPixels",   (signedWord)rectangle->width);
    dictionary_put_integer(area, "heightPixels",  (signedWord)rectangle->height);
    dictionary_put_integer(area, "originXPixels", (signedWord)rectangle->originX);
    dictionary_put_integer(area, "originYPixels", (signedWord)rectangle->originY);

    dictionary_put_integer(safeArea, "widthPixels",   (signedWord)rectangle->safeWidth);
    dictionary_put_integer(safeArea, "heightPixels",  (signedWord)rectangle->safeHeight);
    dictionary_put_integer(safeArea, "originXPixels", (signedWord)rectangle->safeOriginX);
    dictionary_put_integer(safeArea, "originYPixels", (signedWord)rectangle->safeOriginY);

    if (!shim_config_flag("MIB3_SHIM_VA_NOOUTSIDE", 1) && boolean_true_variable)
        dictionary_put_object(safeArea, "drawUIOutsideSafeArea", *(void **)boolean_true_variable);

    dictionary_put_object(area, "safeArea", safeArea);
    if (release_object) release_object(safeArea);
    return area;
}

static mutableCoreFoundationArray build_view_areas(int pixelWidth, int pixelHeight)
{
    mutableCoreFoundationArray areas;
    int areaCount = declared_view_area_count();
    int areaIndex;

    if (!create_array || !array_callbacks || !array_append) return 0;
    areas = create_array(0, areaCount, array_callbacks);
    if (!areas) return 0;

    for (areaIndex = 0; areaIndex < areaCount; areaIndex++) {
        viewAreaRectangle rectangle = rectangle_for_area_index(areaIndex, pixelWidth, pixelHeight);
        mutableCoreFoundationDictionary areaDictionary = build_area_dictionary(&rectangle);
        clusterGeometry geometry;
        int classification;

        if (!areaDictionary) continue;
        array_append(areas, areaDictionary);
        if (release_object) release_object(areaDictionary);

        resolve_cluster_geometry(&geometry);
        classification = classify_safe_area(rectangle.safeWidth, rectangle.safeHeight,
                                            pixelWidth, geometry.widthInMillimetres);
        log_number("view-areas", "area index", (word64)areaIndex, 0);
        log_number("view-areas", "  safe width",  (word64)rectangle.safeWidth, 0);
        log_number("view-areas", "  safe height", (word64)rectangle.safeHeight, 0);
        log_number("view-areas", "  classification", (word64)classification, 0);
        if (rectangle.safeHeight <= eta_class_height_threshold(pixelWidth, geometry.widthInMillimetres))
            log_message("view-areas", "  arrival time will be suppressed (safe area too short)");
    }
    return areas;
}

/* ---- Seam 1: AirPlayInfoArrayAddScreenDisplay ---------------------------- */
static int display_list_already_has_cluster(void **displayList)
{
    coreFoundationArray list = displayList ? *(coreFoundationArray *)displayList : 0;
    long entryCount;
    long entryIndex;
    int wantedType = (int)shim_config_number("MIB3_SHIM_TYPE", 111);

    if (!list || !array_count || !array_value_at) return 0;
    entryCount = array_count(list);
    for (entryIndex = 0; entryIndex < entryCount; entryIndex++) {
        coreFoundationObject entry = array_value_at(list, entryIndex);
        if (!object_is_dictionary(entry)) continue;
        if (!dictionary_get((coreFoundationDictionary)entry, keys.type)) continue;
        if ((int)dictionary_get_integer((coreFoundationDictionary)entry, keys.type, 0) == wantedType)
            return 1;
    }
    return 0;
}

static void add_cluster_display_fields(void **displayList, int pixelWidth, int pixelHeight)
{
    coreFoundationArray list = displayList ? *(coreFoundationArray *)displayList : 0;
    long entryCount;
    mutableCoreFoundationDictionary clusterEntry;

    if (!list || !array_count || !array_value_at) return;
    entryCount = array_count(list);
    if (entryCount < 1) return;
    clusterEntry = (mutableCoreFoundationDictionary)array_value_at(list, entryCount - 1);
    if (!object_is_dictionary(clusterEntry)) {
        log_message("advertisement", "no dictionary to annotate");
        return;
    }

    dictionary_put_integer(clusterEntry, "type",
                           (signedWord)shim_config_number("MIB3_SHIM_TYPE", 111));

    if (!shim_config_flag("MIB3_SHIM_NOURL", 0)) {
        char sceneAddress[160];
        shim_advert_get_scene_address(sceneAddress, sizeof(sceneAddress));
        dictionary_put_text(clusterEntry, "initialURL", sceneAddress);
    }

    if (shim_config_flag("MIB3_SHIM_VIEWAREAS", 0)) {
        mutableCoreFoundationArray areas = build_view_areas(pixelWidth, pixelHeight);
        if (areas) {
            int areaCount = 0;
            int initialIndex;

            dictionary_put_object(clusterEntry, "viewAreas", areas);
            if (array_count) areaCount = (int)array_count(areas);

            initialIndex = (int)shim_config_number("MIB3_SHIM_VA_INITIAL", 1);
            if (initialIndex < 0 || (areaCount > 0 && initialIndex >= areaCount)) initialIndex = 0;
            dictionary_put_integer(clusterEntry, "initialViewArea", (signedWord)initialIndex);
            shim_advert_set_current_view_area(initialIndex);
            if (release_object) release_object(areas);
        }
    } else {
        mutableCoreFoundationArray areas = make_empty_array();
        mutableCoreFoundationDictionary singleArea;
        mutableCoreFoundationDictionary safeArea;

        if (!areas) return;
        singleArea = create_dictionary ? create_dictionary(0, 0, dictionary_key_callbacks,
                                                           dictionary_value_callbacks) : 0;
        safeArea   = create_dictionary ? create_dictionary(0, 0, dictionary_key_callbacks,
                                                           dictionary_value_callbacks) : 0;
        if (singleArea && safeArea) {
            dictionary_put_integer(singleArea, "widthPixels",   (signedWord)pixelWidth);
            dictionary_put_integer(singleArea, "heightPixels",  (signedWord)pixelHeight);
            dictionary_put_integer(singleArea, "originXPixels", 0);
            dictionary_put_integer(singleArea, "originYPixels", 0);
            dictionary_put_integer(safeArea, "widthPixels",   (signedWord)pixelWidth);
            dictionary_put_integer(safeArea, "heightPixels",  (signedWord)pixelHeight);
            dictionary_put_integer(safeArea, "originXPixels", 0);
            dictionary_put_integer(safeArea, "originYPixels", 0);
            if (!shim_config_flag("MIB3_SHIM_VA_NOOUTSIDE", 1) && boolean_true_variable)
                dictionary_put_object(safeArea, "drawUIOutsideSafeArea",
                                      *(void **)boolean_true_variable);
            dictionary_put_object(singleArea, "safeArea", safeArea);
            array_append(areas, singleArea);
            dictionary_put_object(clusterEntry, "viewAreas", areas);
            dictionary_put_integer(clusterEntry, "initialViewArea", 0);
        }
        if (release_object) {
            if (safeArea)   release_object(safeArea);
            if (singleArea) release_object(singleArea);
            if (areas)      release_object(areas);
        }
    }
}

int AirPlayInfoArrayAddScreenDisplay(void **displayList,
                                     const void *displayIdentifier,
                                     int features,
                                     int primaryInputDevice,
                                     int maximumFramesPerSecond,
                                     int widthInPixels,
                                     int heightInPixels,
                                     int widthInMillimetres,
                                     int heightInMillimetres)
{
    clusterGeometry geometry;
    int realResult;
    int clusterResult;
    coreFoundationString clusterIdentifier;
    char configuredIdentifier[64];
    char configuredAddress[160];

    log_message("advertisement", "entered");
    resolve_all_symbols();
    shim_ensure_ppid();

    if (!the_real_add_screen_display) {
        log_message("advertisement", "the real function was not found");
        return -1;
    }

    realResult = ((int (*)(void *, const void *, int, int, int, int, int, int, int))
                  the_real_add_screen_display)(displayList, displayIdentifier, features,
                                               primaryInputDevice, maximumFramesPerSecond,
                                               widthInPixels, heightInPixels,
                                               widthInMillimetres, heightInMillimetres);

    log_number("advertisement", "real result", (word64)(word32)realResult, 0);
    log_number("advertisement", "gate open", (word64)activation_gate_is_open(), 0);

    if (realResult != 0) return realResult;
    if (!shim_config_flag("MIB3_SHIM_ADD", 1)) {
        __atomic_store_n(&cluster_was_advertised, 0, __ATOMIC_RELEASE);
        return realResult;
    }
    if (!activation_gate_is_open()) {
        __atomic_store_n(&cluster_was_advertised, 0, __ATOMIC_RELEASE);
        return realResult;
    }

    if (!runtime_is_ready()) {
        log_message("advertisement", "the CoreFoundation runtime is unavailable - "
                                      "passing the call through untouched");
        return realResult;
    }

    if (display_list_already_has_cluster(displayList)) {
        __atomic_store_n(&cluster_was_advertised, 1, __ATOMIC_RELEASE);
        log_message("advertisement", "cluster already present - not added twice");
        return realResult;
    }

    if (!shim_config_get("MIB3_SHIM_CUUID", configuredIdentifier, sizeof(configuredIdentifier))
        || !configuredIdentifier[0])
        copy_bounded(configuredIdentifier, sizeof(configuredIdentifier),
                     "4d494233-0000-4000-8000-000000000001");

    if (!shim_config_get("MIB3_SHIM_URL", configuredAddress, sizeof(configuredAddress))
        || !configuredAddress[0])
        copy_bounded(configuredAddress, sizeof(configuredAddress), DEFAULT_CLUSTER_SCENE);

    shim_spin_lock(&advert_state_lock);
    copy_bounded(cluster_display_identifier, sizeof(cluster_display_identifier),
                 configuredIdentifier);
    copy_bounded(cluster_scene_address, sizeof(cluster_scene_address), configuredAddress);
    shim_spin_unlock(&advert_state_lock);

    clusterIdentifier = make_string(configuredIdentifier);
    resolve_cluster_geometry(&geometry);

    log_message("advertisement", "adding the cluster display");
    log_number("advertisement", "cluster width",  (word64)geometry.widthInPixels, 0);
    log_number("advertisement", "cluster height", (word64)geometry.heightInPixels, 0);
    log_number("advertisement", "cluster width in mm",  (word64)geometry.widthInMillimetres, 0);
    log_number("advertisement", "cluster height in mm", (word64)geometry.heightInMillimetres, 0);
    log_number("advertisement", "advertised frames per second",
               shim_config_number("MIB3_SHIM_FPS", 60), 0);

    clusterResult = ((int (*)(void *, const void *, int, int, int, int, int, int, int))
                     the_real_add_screen_display)(
                        displayList, clusterIdentifier,
                        (int)shim_config_number("MIB3_SHIM_CFEAT", 0x0A),
                        (int)shim_config_number("MIB3_SHIM_CINDEV", 0),
                        (int)shim_config_number("MIB3_SHIM_FPS", 60),
                        geometry.widthInPixels, geometry.heightInPixels,
                        geometry.widthInMillimetres, geometry.heightInMillimetres);

    log_number("advertisement", "cluster result", (word64)(word32)clusterResult, 0);
    if (clusterResult == 0) {
        add_cluster_display_fields(displayList, geometry.widthInPixels, geometry.heightInPixels);
        __atomic_store_n(&cluster_was_advertised, 1, __ATOMIC_RELEASE);
    }
    if (release_object && clusterIdentifier) release_object(clusterIdentifier);
    return realResult;
}

/* ---- Seam 3: AirPlayCopyServerInfo --------------------------------------- */
static int complete_display_entry(mutableCoreFoundationDictionary entry,
                                  int isClusterEntry, signedWord nightModeValue)
{
    coreFoundationObject identifierValue;

    if (!entry || !object_is_dictionary(entry) || !create_dictionary
        || !dictionary_set || !dictionary_get) return 0;
    identifierValue = (coreFoundationObject)dictionary_get(entry, keys.uniqueIdentifier);

    if (identifierValue && !dictionary_get(entry, keys.identifier))
        dictionary_set(entry, keys.identifier, identifierValue);

    if (isClusterEntry) {
        if (!dictionary_get(entry, keys.name))
            dictionary_set(entry, keys.name, keys.instrumentClusterName);
        if (!dictionary_get(entry, keys.properties)) {
            mutableCoreFoundationArray properties = make_empty_array();
            if (properties) {
                array_append(properties, keys.instrumentClusterName);
                dictionary_set(entry, keys.properties, properties);
                if (release_object) release_object(properties);
            }
        }
    }

    if (dictionary_set_integer) {
        if (!dictionary_get(entry, keys.cornerMasks)) {
            if (boolean_false_variable)
                dictionary_set(entry, keys.cornerMasks, *(void **)boolean_false_variable);
            else
                dictionary_set_integer(entry, keys.cornerMasks, 0);
        }
        if (!dictionary_get(entry, keys.limitedUserInterface))
            dictionary_set_integer(entry, keys.limitedUserInterface, 0);
        if (!dictionary_get(entry, keys.nightMode))
            dictionary_set_integer(entry, keys.nightMode, nightModeValue);
    }

    if (!dictionary_get(entry, keys.limitedUserInterfaceElements)) {
        mutableCoreFoundationArray elements = make_empty_array();
        if (elements) {
            dictionary_set(entry, keys.limitedUserInterfaceElements, elements);
            if (release_object) release_object(elements);
        }
    }

    if (!dictionary_get(entry, keys.initialVideoStreams) && identifierValue) {
        mutableCoreFoundationArray streamsList = make_empty_array();
        if (streamsList) {
            mutableCoreFoundationDictionary streamEntry =
                create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
            if (streamEntry) {
                dictionary_put_integer(streamEntry, "originXPixels", 0);
                dictionary_put_integer(streamEntry, "originYPixels", 0);
                dictionary_put_integer(streamEntry, "zIndex", 0);
                dictionary_put_object(streamEntry, "uuid", identifierValue);
                array_append(streamsList, streamEntry);
                if (release_object) release_object(streamEntry);
            }
            dictionary_set(entry, keys.initialVideoStreams, streamsList);
            if (release_object) release_object(streamsList);
        }
    }

    if (isClusterEntry && !dictionary_get(entry, keys.adjacentViewAreas)) {
        mutableCoreFoundationArray adjacent = make_empty_array();
        if (adjacent) {
            dictionary_set(entry, keys.adjacentViewAreas, adjacent);
            if (release_object) release_object(adjacent);
        }
    }
    return 1;
}

static void build_display_panels(mutableCoreFoundationDictionary infoDictionary)
{
    coreFoundationObject displayList;
    mutableCoreFoundationArray panels;
    long displayCount;
    long displayIndex;

    displayList = (coreFoundationObject)dictionary_get(infoDictionary, keys.displays);
    if (!object_is_array(displayList) || !create_array || !array_callbacks
        || !create_dictionary) return;

    panels = create_array(0, 0, array_callbacks);
    if (!panels) return;

    displayCount = array_count((coreFoundationArray)displayList);
    for (displayIndex = 0; displayIndex < displayCount; displayIndex++) {
        mutableCoreFoundationDictionary display =
            (mutableCoreFoundationDictionary)array_value_at((coreFoundationArray)displayList,
                                                            displayIndex);
        coreFoundationString displayIdentifier;
        mutableCoreFoundationDictionary panel;
        char panelIdentifier[96];
        unsigned long length = 0;
        int isCluster;

        if (!object_is_dictionary(display)) continue;
        displayIdentifier = (coreFoundationString)dictionary_get(display, keys.uniqueIdentifier);
        if (!displayIdentifier || !read_string_characters) continue;
        panelIdentifier[0] = '\0';
        if (!read_string_characters(displayIdentifier, panelIdentifier,
                                    sizeof(panelIdentifier) - 16, STRING_ENCODING_UTF8)) continue;
        while (panelIdentifier[length]) length++;
        {
            const char *suffix = "-panel";
            int suffixIndex = 0;
            while (suffix[suffixIndex] && length < sizeof(panelIdentifier) - 1)
                panelIdentifier[length++] = suffix[suffixIndex++];
            panelIdentifier[length] = '\0';
        }

        panel = create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
        if (!panel) continue;

        dictionary_put_text(panel, "uid", panelIdentifier);
        dictionary_put_integer(panel, "widthPixels",  dictionary_read_integer(display, "widthPixels", 0));
        dictionary_put_integer(panel, "heightPixels", dictionary_read_integer(display, "heightPixels", 0));
        dictionary_put_integer(panel, "widthPhysical",
                               dictionary_read_integer(display, "widthPhysical", 0));
        dictionary_put_integer(panel, "heightPhysical",
                               dictionary_read_integer(display, "heightPhysical", 0));

        isCluster = ((int)dictionary_read_integer(display, "type", 0) == 111);
        {
            mutableCoreFoundationArray properties = make_empty_array();
            if (properties) {
                if (isCluster) array_append(properties, keys.showsInstruments);
                dictionary_put_object(panel, "properties", properties);
                if (release_object) release_object(properties);
            }
        }
        {
            mutableCoreFoundationArray streamsList = make_empty_array();
            mutableCoreFoundationDictionary streamEntry =
                create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
            if (streamsList && streamEntry) {
                dictionary_put_integer(streamEntry, "originXPixels", 0);
                dictionary_put_integer(streamEntry, "originYPixels", 0);
                dictionary_put_integer(streamEntry, "zIndex", 0);
                dictionary_put_object(streamEntry, "uuid", displayIdentifier);
                array_append(streamsList, streamEntry);
                dictionary_put_object(panel, "initialVideoStreams", streamsList);
            }
            if (release_object) {
                if (streamEntry) release_object(streamEntry);
                if (streamsList) release_object(streamsList);
            }
        }
        array_append(panels, panel);
        if (release_object) release_object(panel);
    }
    dictionary_set(infoDictionary, keys.displayPanels, panels);
    if (release_object) release_object(panels);
}

static int complete_info_dictionary(mutableCoreFoundationDictionary infoDictionary)
{
    coreFoundationObject displayList;
    mutableCoreFoundationDictionary mainDisplay = 0;
    mutableCoreFoundationDictionary clusterDisplay = 0;
    long displayCount;
    long displayIndex;
    signedWord nightModeValue = 0;

    if (!infoDictionary || !dictionary_get || !array_count || !array_value_at) return 0;

    displayList = (coreFoundationObject)dictionary_get(infoDictionary, keys.displays);
    if (!object_is_array(displayList)) {
        log_message("info", "no display list in the answer");
        return 0;
    }
    displayCount = array_count((coreFoundationArray)displayList);
    for (displayIndex = 0; displayIndex < displayCount; displayIndex++) {
        coreFoundationObject entry = array_value_at((coreFoundationArray)displayList, displayIndex);
        if (!object_is_dictionary(entry)) continue;
        if ((int)dictionary_get_integer((coreFoundationDictionary)entry, keys.type, 0) == 111
            && !clusterDisplay)
            clusterDisplay = (mutableCoreFoundationDictionary)entry;
        else if (!mainDisplay)
            mainDisplay = (mutableCoreFoundationDictionary)entry;
    }
    if (!clusterDisplay) {
        log_message("info", "no cluster display present - publishing nothing");
        return 0;
    }

    if (mainDisplay) nightModeValue = dictionary_get_integer(mainDisplay, keys.nightMode, 0);
    if (mainDisplay && shim_config_flag("MIB3_SHIM_MAINMOD", 1))
        complete_display_entry(mainDisplay, 0, nightModeValue);
    complete_display_entry(clusterDisplay, 1, nightModeValue);

    {
        coreFoundationObject carNightValue =
            mainDisplay ? (coreFoundationObject)dictionary_get(mainDisplay, keys.nightMode) : 0;
        if (carNightValue && dictionary_set) {
            dictionary_set(clusterDisplay, keys.nightMode, carNightValue);
            log_message("info", "cluster night mode mirrored from the main display");
        }
    }

    if (shim_config_flag("MIB3_SHIM_PANELS", 1)) {
        build_display_panels(infoDictionary);
    } else if (dictionary_set) {
        dictionary_set(infoDictionary, keys.displayPanels, displayList);
    }

    {
        mutableCoreFoundationArray features = make_empty_array();
        if (features) {
            coreFoundationObject existing =
                (coreFoundationObject)dictionary_get(infoDictionary, keys.extendedFeatures);
            long existingCount = object_is_array(existing) ? array_count((coreFoundationArray)existing) : 0;
            long existingIndex;

            for (existingIndex = 0; existingIndex < existingCount; existingIndex++) {
                coreFoundationObject feature =
                    array_value_at((coreFoundationArray)existing, existingIndex);
                char featureText[64];
                int alreadyOurs = 0;

                featureText[0] = '\0';
                if (!feature || !read_string_characters) continue;
                if (!read_string_characters((coreFoundationString)feature, featureText,
                                            sizeof(featureText), STRING_ENCODING_UTF8)) continue;
                if (!strcmp(featureText, "altScreen")) alreadyOurs = 1;
                if (!strcmp(featureText, "viewAreas")) alreadyOurs = 1;
                if (!alreadyOurs) array_append(features, feature);
            }
            if (shim_config_flag("MIB3_SHIM_EXTFEAT", 1)) {
                array_append(features, keys.altScreenFeature);
                array_append(features, keys.viewAreasFeature);
            }
            dictionary_set(infoDictionary, keys.extendedFeatures, features);
            if (release_object) release_object(features);
        }
    }

    log_number("info", "displays", (word64)displayCount, 0);
    log_message("info", "dictionary completed");
    return 1;
}

void *AirPlayCopyServerInfo(void *server, void *unusedSecondArgument, void *errorOut)
{
    void *infoDictionary = 0;

    resolve_all_symbols();
    log_message("info", "entered");
    shim_ensure_ppid();

    if (the_real_copy_server_info)
        infoDictionary = ((void *(*)(void *, void *, void *))the_real_copy_server_info)(
                            server, unusedSecondArgument, errorOut);

    if (infoDictionary && shim_config_flag("MIB3_SHIM_INFO", 1) && activation_gate_is_open()) {
        if (runtime_is_ready())
            complete_info_dictionary((mutableCoreFoundationDictionary)infoDictionary);
        else
            log_message("info", "the CoreFoundation runtime is unavailable");
    }

    return infoDictionary;
}

/* ---- Seam 5: AirPlayReceiverSessionSetNightMode --------------------------
 * The car's day/night flip arrives here from libCarPlayAppFramework (dio).
 * Forward the stock call for the main display, remember the value for the
 * stream-start replay, then mirror it to the cluster display, which advertises
 * its own nightMode and so is skipped by the UUID-less stock update. */
int AirPlayReceiverSessionSetNightMode(void *session, int night,
                                       void *completion, void *context)
{
    int result = -1;

    resolve_all_symbols();
    command_note_night_mode(night);
    if (the_real_session_set_night_mode)
        result = ((int (*)(void *, int, void *, void *))the_real_session_set_night_mode)(
                      session, night, completion, context);
    log_number("night-mode", "dio update (1=night)", (word64)(night ? 1 : 0), 0);
    /* The cluster command is queued for the receiver thread; never send
     * synchronously from the framework seam callback. */
    return result;
}
