package hmilive.cps;

import de.vw.mib.graphics.Color;
import de.vw.mib.graphics.Color4b;
import de.vw.mib.graphics.Insets;
import de.vw.mib.graphics.image.Image;
import de.vw.mib.graphics.image.ScaleImage;
import de.vw.mib.timer.Invoker;
import de.vw.mib.widgets.AbstractWidget;
import de.vw.mib.widgets.ListItem;
import de.vw.mib.widgets.View;
import de.vw.mib.widgets.WidgetList;
import de.vw.mib.widgets.controller.DefaultDropDownButtonController;
import de.vw.mib.widgets.controller.WidgetController;
import de.vw.mib.widgets.event.OutEventAdapter;
import de.vw.mib.widgets.interfaces.WidgetCloneFactory;
import de.vw.mib.widgets.interfaces.WidgetCloneable;
import de.vw.mib.widgets.models.*;
import de.vw.mib.widgets.params.WidgetParams;
import de.vw.mib.widgets.ui.WidgetUI;
import de.vw.mib.view.internal.LocalViewHandlerFactory;
import de.vw.mib.widgets.list.ListItemTransfer;
import de.vw.mib.viewmanager.internal.ViewHandler;
import de.vw.mib.app.framework.AppDefinition;

import java.lang.reflect.*;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.*;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.function.Predicate;

/**
 * "Carplay Settings" — INSTRUMENT CLUSTER variant (host = CAR_SETUP_MFA_SETTINGS).
 *
 * The two controls are the EXACT items developed for the System-settings page (the
 * cps agent): a DropDownButton + DropDown pair cloned from SYSTEM_SETUP_MAIN's
 * ListItemUnmountSafely / DropDown_Unmount donors, and an ETA checkbox row cloned
 * from ListItemDisplay with the headline ImageGlowContainer checkbox anatomy.
 *
 * The ONE change vs cps is where they live and where their donors come from:
 *   - DONORS are read from the SYSTEM_SETUP_MAIN view, even while another view is
 *     on screen (view lookup covers current views AND the framework's cached
 *     SmartViewHandlers).  Donor templates are captured once and kept detached,
 *     so cache eviction cannot take them away.
 *   - The built rows are HOSTED in the CAR_SETUP_MFA_SETTINGS list's parent
 *     container (the native WidgetList is never mutated), follow its viewport
 *     and extend its scroll maximum.  The dropdown overlay is a view-root child.
 *
 * State files (same contract as cps):
 *   /dev/shm/carplay_mode  (off | minimal | full)
 *   /dev/shm/carplay_eta   (on | off)
 */
final class UiImpl {
    private static final String HOST_VIEW = "CAR_SETUP_MFA_SETTINGS";
    private static final String DONOR_VIEW = "SYSTEM_SETUP_MAIN";

    private static final String[] MODES = {"off", "minimal", "full"};
    private static final String[] LABELS = {"Off", "Minimal", "Full"};
    private static final String SECTION_TITLE = "Carplay Settings";
    private static final String MODE_ROW_LABEL = "Guidance cards";
    private static final String ENABLED_ROW_LABEL = "Cluster map";
    private static final String ETA_ROW_LABEL = "ETA card";

    private static final int ROW_X = 30, ROW_W = 1139, ROW_H = 94;
    private static final int ROW_STEP = 91;          // stock row pitch (94 height, 3 px overlap)
    private static final int LIST_WINDOW_H = 549;
    private static final int BOX_OFF = 628, BOX_ON = 627;
    private static final int DISABLED_ALPHA = 102;   // VW native 0x66 disabled alpha
    private static final int SECTION_H = 4 * ROW_STEP; // 364 px top padding for our 4 rows

    private final String tag = getClass().getPackage().getName();
    private String logPath = "/dev/shm/hmilive/cpsic.log";
    private String enabledPath = "/dev/shm/carplay_enabled";
    private String modePath = "/dev/shm/carplay_mode", etaPath = "/dev/shm/carplay_eta";
    private boolean restore;
    private long watchdogMs = 1000;

    private UiLog log;
    private Object bc, dispatcher;

    // host page
    private View view;                              // CAR_SETUP_MFA_SETTINGS (current view)
    private WidgetList list;                        // native list — NEVER mutated
    private ContainerModel listContainer;           // its parent Container: our rows live here
    private WidgetModel scroller;
    private WidgetModel titleRow, enabledRow, modeRow, etaRow;  // CpsListItem rows inserted as the first WidgetList items
    private ListItemTransfer origTransfer;
    private WidgetCloneFactory origCloneFactory;
    private boolean transferProxyInstalled;
    private WidgetModel modeButton;                 // DropDownButton inside modeRow
    private WidgetModel dropContainer, dropDown, inactive;
    private final List<WidgetModel> items = new ArrayList<>();      // Off/Minimal/Full rows
    private final List<WidgetModel> itemBoxes = new ArrayList<>();
    private final List<Image> boxOn = new ArrayList<>(), boxOff = new ArrayList<>();
    private Image enabledOff, enabledOn, etaOff, etaOn;
    private WidgetModel enabledBox, etaBox;
    private final List<Object[]> clickArm = new ArrayList<>();
    private final java.util.concurrent.ScheduledExecutorService alignSched =
            java.util.concurrent.Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "cpsic-align"); t.setDaemon(true); return t;
            });
    private int alignTry;


    // donor templates: detached clones of the SYSTEM_SETUP_MAIN widgets, captured
    // the first time that view is reachable (current view OR cached handler).
    private WidgetModel tplRow, tplGlow, tplDropRow, tplDropCtn;
    private boolean donorCaptured, donorWaitLogged, offscreenLogged, quoteFixLogged;

    private boolean clusterEnabled = true;
    private String mode = "off";
    private boolean eta, healthy;
    private int installFails;

    UiImpl(String args) {
        String[] t = args == null ? new String[0] : args.trim().split("\\s+");
        for (int i = 0; i < t.length; i++) {
            if ("--log".equals(t[i]) && i + 1 < t.length) logPath = t[++i];
            else if ("--enabled".equals(t[i]) && i + 1 < t.length) enabledPath = t[++i];
            else if ("--mode".equals(t[i]) && i + 1 < t.length) modePath = t[++i];
            else if ("--eta".equals(t[i]) && i + 1 < t.length) etaPath = t[++i];
            else if ("--restore".equals(t[i])) restore = true;
            else if ("--watchdog-ms".equals(t[i]) && i + 1 < t.length)
                try { watchdogMs = Long.parseLong(t[++i]); } catch (Throwable ignored) { }
        }
    }

    void run() {
        long t0 = System.currentTimeMillis();
        log = new UiLog(logPath, tag);
        log.log("=== CPSIC " + tag + " " + (restore ? "RESTORE" : "START") + " ===");
        try {
            bc = Class.forName("com.lge.mib3oi.dsi.base.ServiceManager").getField("bundleContext").get(null);
            dispatcher = svc("de.vw.mib.event.dispatcher.FrameworkEventDispatcher");
            if (bc == null || dispatcher == null) return;
            if (restore) killForeignWatchdogs(true);
            else killForeignWatchdogs(false);   // drop old cps/cpsic watchdogs BEFORE we touch the view
            onUi(() -> { try { if (restore) restoreNow(); else install(); } catch (Throwable t) { log.log("install failed: " + stack(t)); } });
            if (!restore) startWatchdog();
        } catch (Throwable t) {
            log.log("fatal: " + stack(t));
        } finally {
            log.log("=== CPSIC " + tag + " DONE ms=" + (System.currentTimeMillis() - t0) + " ===");
            log.flush();
        }
    }

    private void onUi(Runnable r) throws Throwable {
        CountDownLatch done = new CountDownLatch(1);
        ((Invoker) dispatcher).invoke(() -> { try { r.run(); } finally { done.countDown(); } });
        done.await(20, TimeUnit.SECONDS);
    }

    // ---------------------------------------------------------- view lookup
    // Any view, not just the current one: current views first, then the framework's
    // cached SmartViewHandlers (DesktopManagerImpl.services.smartViewHandlerProvider
    // .viewHandlerCache.elements()), then the provider's live views map.

    private View viewByName(Object desktop, String name) {
        try {
            Object o = call(desktop, "getCurrentViews");
            if (o instanceof Object[]) for (Object x : (Object[]) o)
                if (x instanceof View && name.equals(((View) x).get_name())) return (View) x;
            Object services = field(desktop, "services");
            Object provider = field(services, "smartViewHandlerProvider");
            if (provider != null) {
                Object cache = field(provider, "viewHandlerCache");
                if (cache != null) {
                    Object els = call(cache, "elements");
                    if (els instanceof Object[]) for (Object e : (Object[]) els) {
                        try {
                            Object v = call(e, "getView");
                            if (v instanceof View && name.equals(((View) v).get_name())) return (View) v;
                        } catch (Throwable ignored) { }
                    }
                }
                Object views = field(provider, "views");
                if (views instanceof Map) for (Object e : ((Map<?, ?>) views).values()) {
                    try {
                        Object v = call(e, "getView");
                        if (v instanceof View && name.equals(((View) v).get_name())) return (View) v;
                    } catch (Throwable ignored) { }
                }
            }
        } catch (Throwable t) {
            log.log("viewByName(" + name + "): " + t);
        }
        return null;
    }

    private View currentViewByName(Object desktop, String name) throws Throwable {
        Object o = call(desktop, "getCurrentViews");
        if (o instanceof Object[]) for (Object x : (Object[]) o)
            if (x instanceof View && name.equals(((View) x).get_name())) return (View) x;
        return null;
    }

    // ------------------------------------------------------------- install

    private void install() throws Throwable {
        Object desktop = svc("de.vw.mib.desktop.DesktopManager");
        View v = currentViewByName(desktop, HOST_VIEW);
        if (v == null) { log.log("view " + HOST_VIEW + " not current; watchdog will retry"); return; }
        view = v; clusterEnabled = readEnabled(); mode = readMode(); eta = readEta();
        try { Files.write(Paths.get(enabledPath), ((clusterEnabled ? "on" : "off") + "\n").getBytes("UTF-8")); } catch (Throwable ignored) { }
        try { Files.write(Paths.get(modePath), (mode + "\n").getBytes("UTF-8")); } catch (Throwable ignored) { }

        // strip a previous build's widgets -- only if present
        WidgetModel[] cur = v.getChildren();
        int stripped = 0;
        for (WidgetModel c : cur) if (isCps(c)) stripped++;
        if (stripped > 0) {
            List<WidgetModel> base = new ArrayList<>();
            for (WidgetModel c : cur) if (!isCps(c)) base.add(c);
            v.setChildren(base.toArray(new WidgetModel[0]));
            log.log("stripped previous build: " + stripped + " view widgets");
        }

        // host-page donors (this page's own row/title styles)
        WidgetModel titleD = byName(v, "ListItem_Title_MFA");
        WidgetModel inactiveD = byName(v, "InactiveArea");
        list = (WidgetList) find(v, w -> w instanceof WidgetList);
        if (titleD == null || list == null) throw new IllegalStateException("host donors missing title=" + titleD + " list=" + list);
        listContainer = (ContainerModel) list.getParent();
        scroller = byName(list, "Scrollbar");
        restoreNativeListState();  // undo padding/overlay/injected state left by older experimental builds

        // strip previous CPS widgets from the list container too (when re-attached over an old build)
        try {
            WidgetModel[] k0 = listContainer.getChildren();
            boolean any = false;
            for (WidgetModel k : k0) if (isCps(k)) any = true;
            if (any) {
                List<WidgetModel> kk = new ArrayList<>();
                for (WidgetModel k : k0) if (!isCps(k)) kk.add(k);
                listContainer.setChildren(kk.toArray(new WidgetModel[0]));
            }
        } catch (Throwable ignored) { }

        if (!donorCaptured && !captureDonors(desktop)) {
            if (!donorWaitLogged) {
                donorWaitLogged = true;
                log.log("donor view " + DONOR_VIEW + " not reachable yet (current or cached); "
                        + "open System settings once so donors can be captured");
            }
            return;
        }

        items.clear(); itemBoxes.clear(); boxOn.clear(); boxOff.clear(); clickArm.clear();
        log.log("geometry: native itemCount=" + list.get_itemCount() + " max=" + list.getMaximum()
                + " vp=" + list.getViewport() + " listY=" + list.get_y() + " listH=" + list.get_height());

        // ---- section title row "Carplay Settings" (host page's own title donor)
        titleRow = cloneAsCpsRow(titleD, "CPS_TitleRow");
        initWidget(titleRow);
        fixListItem((ListItem) titleRow);
        titleRow.set_visible(true); titleRow.set_enabled(true); titleRow.set_alpha(255); titleRow.set_availableInVariant(true);
        setText(byName(titleRow, "MFAContent_Tiitle"), SECTION_TITLE);
        place(titleRow, ROW_X, 0, ROW_W, ROW_H);

        // ---- master toggle: Cluster map (same native checkbox anatomy, first setting)
        buildToggleRow();

        // ---- EXACT cps item 1: Guidance cards dropdown (donor pair from SYSTEM_SETUP_MAIN)
        buildDropdown();

        // ---- EXACT cps item 2: ETA card checkbox row (ListItemDisplay + glow anatomy)
        buildEtaRow();
        applyEnabled();

        // ---- insert our 4 rows as the first real list items in WidgetList
        try {
            prepareListRow(titleRow);
            prepareListRow(enabledRow);
            prepareListRow(modeRow);
            prepareListRow(etaRow);
            insertRowsIntoList();

            List<WidgetModel> next = new ArrayList<>(Arrays.asList(v.getChildren()));
            next.removeIf(this::isCps);
            next.add(dropContainer);           // LAST -> topmost overlay
            v.setChildren(next.toArray(new WidgetModel[0]));

            fixStockQuoteTitle();
            v.invalidate();
            repaintAll();
            donorWaitLogged = false;
            log.log("installed in " + HOST_VIEW + ": Carplay rows inserted as first list items; itemCount="
                    + list.get_itemCount() + " max=" + list.getMaximum() + " vp=" + list.getViewport()
                    + " listChildren=" + list.getChildren().length + " scrollType=" + list.get_scrollTypeTouch());
        } catch (Throwable t) {
            log.log("attach failed: " + stack(t));
            try { restoreNow(); } catch (Throwable t2) { log.log("self-heal failed: " + stack(t2)); }
        }
    }

    /** Capture detached donor templates from SYSTEM_SETUP_MAIN — current, cached,
     *  or instantiated offscreen via the SystemSettings app's LocalViewHandlerFactory. */
    private boolean captureDonors(Object desktop) {
        if (donorCaptured) return true;
        View dv = viewByName(desktop, DONOR_VIEW);
        if (dv != null) return captureDonorsFrom(dv, "current/cached");
        ViewHandler vh = null;
        try {
            vh = createOffscreenSsm();
            if (vh == null) return false;
            Object v = vh.getView();
            if (!(v instanceof View)) return false;
            return captureDonorsFrom((View) v, "offscreen");
        } catch (Throwable t) {
            if (!offscreenLogged) { offscreenLogged = true; log.log("offscreen donor view failed: " + stack(t)); }
            return false;
        } finally {
            if (vh != null) {
                try { vh.teardown(); } catch (Throwable ignored) { }
                try { vh.destroy(); } catch (Throwable ignored) { }
            }
        }
    }

    private boolean captureDonorsFrom(View dv, String source) {
        if (donorCaptured) return true;
        try {
            WidgetModel rowD = byName(dv, "ListItemDisplay");
            WidgetModel glowD = byName(byName(dv, "headline"), "ImageGlowContainer");
            WidgetModel dropRowD = byName(dv, "ListItemUnmountSafely");
            WidgetModel dropCtnD = byName(dv, "DropDown_Unmount");
            if (rowD == null || glowD == null || dropRowD == null || dropCtnD == null) {
                log.log("donor widgets missing in " + DONOR_VIEW + " (" + source + "): row=" + rowD + " glow=" + glowD
                        + " dropRow=" + dropRowD + " dropCtn=" + dropCtnD);
                return false;
            }
            tplRow = clone(rowD, "CPS_TplRow");
            tplGlow = clone(glowD, "CPS_TplGlow");
            WidgetModel[] pair = clonePair(dropRowD, "CPS_TplDropRow", dropCtnD, "CPS_TplDropCtn");
            tplDropRow = pair[0]; tplDropCtn = pair[1];
            donorCaptured = true;
            log.log("donor templates captured from " + DONOR_VIEW + " (" + source + ")");
            return true;
        } catch (Throwable t) {
            log.log("donor capture failed (" + source + "): " + stack(t));
            return false;
        }
    }

    /** Instantiate SYSTEM_SETUP_MAIN offscreen from the SystemSettings app's own
     *  LocalViewHandlerFactory (view handler short name "Ssm"); never shown. */
    private ViewHandler createOffscreenSsm() throws Throwable {
        Object alm = svc("de.vw.mib.cio.app.framework.AppFrameworkInfoService");
        if (alm == null) throw new IllegalStateException("AppFrameworkInfoService not found");
        Object appCtx = findAppContext(alm, "SystemSettings");
        if (appCtx == null) {
            Object asm = fieldInHierarchy(alm, "assembly");
            Object def = findAppDefinition(asm, "SystemSettings");
            if (def != null) {
                Method initApp = findMethodInHierarchy(alm.getClass(), "initializeApp", 3);
                if (initApp != null) {
                    initApp.setAccessible(true);
                    appCtx = initApp.invoke(alm, def, Boolean.FALSE, Boolean.FALSE);
                    log.log("initializeApp(SystemSettings) -> " + appCtx);
                }
            }
        }
        if (appCtx == null) throw new IllegalStateException("SystemSettings AppContext not found");
        Object uiGate = fieldInHierarchy(appCtx, "appUIGate");
        if (uiGate == null) throw new IllegalStateException("SystemSettings appUIGate is null");
        LocalViewHandlerFactory vhf = (LocalViewHandlerFactory) fieldInHierarchy(uiGate, "viewHandlerFactory");
        if (vhf == null) {
            Object appServices = fieldInHierarchy(uiGate, "appServices");
            if (appServices == null) {
                Method m = findMethodInHierarchy(uiGate.getClass(), "createViewHandlerAppService", 1);
                if (m != null) { m.setAccessible(true); appServices = m.invoke(uiGate, new Object[]{null}); }
            }
            if (appServices != null) {
                Method m = findMethodInHierarchy(uiGate.getClass(), "newViewHandlerFactory", 1);
                if (m != null) { m.setAccessible(true); vhf = (LocalViewHandlerFactory) m.invoke(uiGate, appServices); }
            }
        }
        if (vhf == null) throw new IllegalStateException("SystemSettings viewHandlerFactory is null");
        ViewHandler vh = vhf.createViewHandler("Ssm");
        if (vh == null) throw new IllegalStateException("createViewHandler(Ssm) returned null");
        vh.create();
        vh.setup();
        return vh;
    }

    private Object findAppContext(Object alm, String target) throws Throwable {
        for (String mapField : new String[]{"appContexts", "initiatilizedManagedApps"}) {
            Object obj = fieldInHierarchy(alm, mapField);
            if (!(obj instanceof Map)) continue;
            for (Object entryObj : ((Map<?, ?>) obj).entrySet()) {
                Map.Entry<?, ?> e = (Map.Entry<?, ?>) entryObj;
                if (matchesAppDef(e.getKey(), target)) return e.getValue();
            }
        }
        return null;
    }

    private Object findAppDefinition(Object asm, String target) throws Throwable {
        if (asm == null) return null;
        Object map = fieldInHierarchy(asm, "appDefinitions");
        if (!(map instanceof Map)) return null;
        for (Object v : ((Map<?, ?>) map).values()) if (matchesAppDef(v, target)) return v;
        return null;
    }

    private boolean matchesAppDef(Object def, String target) {
        if (!(def instanceof AppDefinition)) return false;
        AppDefinition d = (AppDefinition) def;
        return target.equals(d.getAppName()) || target.equals(d.getAppType());
    }

    /** Master "Cluster map" toggle row: same native checkbox anatomy as the ETA row. */
    private void buildToggleRow() throws Exception {
        enabledRow = cloneAsCpsRow(tplRow, "CPS_EnabledRow");
        armRow(enabledRow, ENABLED_ROW_LABEL);
        WidgetModel lbl = byName(enabledRow, "TextLabel");
        if (lbl != null) { lbl.set_x(92); lbl.set_width(640); }
        WidgetModel glow = clone(tplGlow, "CPS_EnabledGlow");
        initWidget(glow);
        enabledBox = byName(glow, "Image");
        Image[] pair = checkboxImages(((StaticImageModel) enabledBox).get_image());
        enabledOff = pair[0]; enabledOn = pair[1];
        StaticImageModel sm = (StaticImageModel) enabledBox;
        sm.set_color(tint(0x1a)); try { sm.set_colorEnabled(true); } catch (Throwable ignored) { }
        ((StaticImageModel) enabledBox).set_image(clusterEnabled ? enabledOn : enabledOff);
        place(enabledBox, 0, 0, 52, 52); enabledBox.set_visible(true);
        disarmCrossfade(enabledBox);
        WidgetModel btn = find(enabledRow, w -> w instanceof AbstractButtonModel);
        if (btn == null) throw new IllegalStateException("enabled button missing");
        WidgetModel[] ek = ((ContainerModel) btn).getChildren();
        WidgetModel[] en = Arrays.copyOf(ek, ek.length + 1); en[ek.length] = glow;
        ((ContainerModel) btn).setChildren(en);
        place(glow, 20, 21, 52, 52);
        place(enabledRow, ROW_X, ROW_STEP, ROW_W, ROW_H);
        click(enabledRow, () -> { log.log("EVENT enabled tapped"); toggleEnabled(); });
    }

    /** EXACT cps dropdown: clone ListItemUnmountSafely + DropDown_Unmount as a pair. */
    private void buildDropdown() throws Exception {
        WidgetModel[] pair = clonePairAsCpsRow(tplDropRow, "CPS_ModeRow", tplDropCtn, "CPS_DropDownContainer");
        modeRow = pair[0]; dropContainer = pair[1];
        modeButton = find(modeRow, w -> w instanceof DropDownButtonModel);
        dropDown = find(dropContainer, w -> w instanceof DropDownModel);
        inactive = byName(dropContainer, "InactiveArea");
        if (modeRow == null || dropContainer == null || modeButton == null || dropDown == null || inactive == null)
            throw new IllegalStateException("dropdown clone incomplete");

        DropDownModel donorDD = (DropDownModel) dropDown;
        WidgetList ddList = (WidgetList) donorDD.get_dropDownListRef();
        if (ddList == null) throw new IllegalStateException("dropdown list not cloned");
        WidgetModel[] ci = {byName(ddList, "Item_SD1"), byName(ddList, "Item_SD2"), byName(ddList, "Item_USB1")};
        for (int i = 0; i < 3; i++) if (ci[i] == null) throw new IllegalStateException("dropdown item " + i + " missing");
        ((ContainerModel) ddList).setChildren(ci);
        ddList.set_itemCount(3);

        armRow(modeRow, null);
        place(modeRow, ROW_X, 2 * ROW_STEP, ROW_W, ROW_H);
        place(dropContainer, 0, 0, 1280, 640);
        dropContainer.set_visible(true);
        initWidget(dropContainer);   // MUST precede configureDropdown
        configureDropdown(ci);
    }

    /** EXACT cps ETA row: ListItemDisplay clone + ImageGlowContainer checkbox. */
    private void buildEtaRow() throws Exception {
        etaRow = cloneAsCpsRow(tplRow, "CPS_EtaRow");
        armRow(etaRow, ETA_ROW_LABEL);
        WidgetModel etaLabel = byName(etaRow, "TextLabel");
        etaLabel.set_x(92); etaLabel.set_width(600);

        WidgetModel etaGlow = clone(tplGlow, "CPS_EtaGlow");
        initWidget(etaGlow);
        etaBox = byName(etaGlow, "Image");
        Image[] pair = checkboxImages(((StaticImageModel) etaBox).get_image());
        etaOff = pair[0]; etaOn = pair[1];
        StaticImageModel sm = (StaticImageModel) etaBox;
        sm.set_color(tint(0x1a)); try { sm.set_colorEnabled(true); } catch (Throwable ignored) { }
        applyEta();
        place(etaBox, 0, 0, 52, 52); etaBox.set_visible(true);
        disarmCrossfade(etaBox);

        WidgetModel etaBtn = find(etaRow, w -> w instanceof AbstractButtonModel);
        if (etaBtn == null) throw new IllegalStateException("ETA button missing");
        WidgetModel[] ek = ((ContainerModel) etaBtn).getChildren();
        WidgetModel[] en = Arrays.copyOf(ek, ek.length + 1); en[ek.length] = etaGlow;
        ((ContainerModel) etaBtn).setChildren(en);
        place(etaGlow, 20, 21, 52, 52);
        place(etaRow, ROW_X, 3 * ROW_STEP, ROW_W, ROW_H);
        click(etaRow, () -> { log.log("EVENT eta tapped"); toggleEta(); });
    }

    private void configureDropdown(WidgetModel[] ci) throws Exception {
        DropDownButtonModel db = (DropDownButtonModel) modeButton;
        DropDownModel dd = (DropDownModel) dropDown;
        db.set_dropDownRef(dd); db.set_inactiveAreaRef((InactiveAreaModel) inactive);
        db.set_openDropDown(true); db.set_openDropDownMode(1); db.set_onCloseAction(0); db.set_focusToInactiveArea(true);
        db.set_visible(true); db.set_enabled(true); db.set_availableInVariant(true);
        ((AbstractButtonModel) modeButton).set_interactive(true);
        dd.set_closeAutomatically(true); dd.set_layoutAutomatically(true); dd.set_closeMode(1);
        dd.set_enabled(true); dd.set_visible(false);
        inactive.set_enabled(true); inactive.set_visible(false);
        setText(byName(modeButton, "Left"), MODE_ROW_LABEL);
        setText(byName(modeButton, "Right"), label(mode));
        armModeButtonEvents();
        clickArm.add(new Object[]{modeButton, (Runnable) this::armModeButtonEvents});
        for (int i = 0; i < 3; i++) {
            final int idx = i;
            WidgetModel it = ci[i];
            fixListItem((ListItem) it);
            it.set_visible(true); it.set_enabled(true); it.set_alpha(255); it.set_availableInVariant(true);
            setText(byName(it, "TextLabel"), LABELS[i]);
            // stock tick pattern: checkbox icon 628/627 from the glow donor image
            StaticImageModel box = (StaticImageModel) byName(it, "Icon");
            Image[] pair = checkboxImages(((StaticImageModel) byName(tplGlow, "Image")).get_image());
            boxOff.add(pair[0]); boxOn.add(pair[1]);
            box.set_image(pair[0]); box.set_color(tint(0xffffff)); try { box.set_colorEnabled(true); } catch (Throwable ignored) { }
            disarmCrossfade(box);
            WidgetModel glow = box.getParent(); if (glow != null) glow.set_visible(true);
            itemBoxes.add(box);
            items.add(it);
            click(find(it, w -> w instanceof AbstractButtonModel), () -> selectMode(idx));
        }
        applyTicks();
    }

    private void armModeButtonEvents() {
        try {
            modeButton.getController().addOutEventListener(new OutEventAdapter() {
                public void outHMIEventFired(String e) {
                    if ("dropDownOpened".equals(e)) { alignTry = 0; alignDropdown(); }
                    log.log("EVENT modeButton: " + e);
                }
            });
        } catch (Throwable t) { log.log("armModeButtonEvents: " + t); }
    }

    // --------------------------------------------------- real list-row insert
    // The WidgetList owns the rows: listItemsAll/listItems templates + LUT.
    // Our 4 rows are CpsListItem subclasses of ListItem so they participate
    // cleanly in the full ViewHandler lifecycle (deActivate -> deInit ->
    // teardown -> setup -> init -> activate -> paint):
    //   1. isTransferEnabled() always returns false -> CloneDataListItemTransfer
    //      never touches them even after teardown+setup resets listItemTransfer.
    //   2. init(ViewModel) wraps the parent WidgetList's WidgetCloneFactory in
    //      CpsCloneFactoryProxy BEFORE AbstractTemplateList.init() creates its
    //      DefaultListLUT and runs validateListImmediately(), so createClones()
    //      gets a real non-null CpsHelperItem instead of NPEing in ViewHandlerImpl
    //      and activate() never dereferences a null helperItemClone.
    //   3. activate() synchronously re-arms button listeners and UI state on
    //      frame 0 of view re-entry.

    private static final int FULL_VALIDATE_FLAGS = -1 & ~262144; // all except expand-delayer bit

    private final class CpsListItem extends ListItem {
        @Override
        public boolean isTransferEnabled() {
            return false;
        }

        @Override
        public void init(ViewModel v) {
            super.init(v);
            setTransferEnabled(false);
            setDataInvalid(false);
            try { set_selectable(false); } catch (Throwable ignored) { }
            try { set_lockable(true); } catch (Throwable ignored) { }
            try { set_draggable(false); } catch (Throwable ignored) { }
            try { setListItemControl(null); } catch (Throwable ignored) { }
            WidgetModel p = getParent();
            if (p instanceof WidgetList) {
                installCloneFactoryProxy((WidgetList) p, false);
            }
            if (this == titleRow && dispatcher instanceof Invoker) {
                ((Invoker) dispatcher).invoke(UiImpl.this::onViewActivatedSync);
            }
        }

        @Override
        public void activate() {
            super.activate();
            if (this == titleRow) {
                onViewActivated();
            }
        }
    }

    private final class CpsHelperItem extends ListItem {
        @Override
        public boolean isTransferEnabled() {
            return false;
        }
    }

    private final class CpsCloneFactoryProxy implements WidgetCloneFactory {
        final WidgetCloneFactory delegate;

        CpsCloneFactoryProxy(WidgetCloneFactory delegate) {
            this.delegate = delegate;
        }

        public WidgetCloneable createWidgetCloneable(WidgetCloneable original) {
            if (original instanceof ListItem && isCps((WidgetModel) original)) {
                return createCpsHelperClone((ListItem) original);
            }
            return delegate != null ? delegate.createWidgetCloneable(original) : null;
        }

        public void destroyWidgetCloneable(WidgetCloneable clone) {
            if (clone instanceof CpsHelperItem || (clone instanceof WidgetModel && isCps((WidgetModel) clone))) {
                return; // synthetic CPS clone: never hand to ViewHandlerImpl
            }
            if (delegate != null) delegate.destroyWidgetCloneable(clone);
        }
    }

    private boolean quietClone;

    private ListItem createCpsHelperClone(ListItem master) {
        quietClone = true;
        try {
            CpsHelperItem h = new CpsHelperItem();
            IdentityHashMap<WidgetModel, WidgetModel> m = new IdentityHashMap<>();
            m.put(master, h);
            h.init(params(master, m), "CPS_Helper_" + master.get_name(), 0);
            h.setChildren(new WidgetModel[0]);
            WidgetUI ui = master.getUI();
            if (ui != null) {
                try { h.setUI((WidgetUI) ui.getClass().getDeclaredConstructor().newInstance()); } catch (Throwable ignored) { }
            }
            WidgetController c = master.getController();
            if (c != null) {
                try { h.setController((WidgetController) c.getClass().getDeclaredConstructor().newInstance()); } catch (Throwable ignored) { }
            }
            try { h.set_selectable(false); } catch (Throwable ignored) { }
            try { h.set_draggable(false); } catch (Throwable ignored) { }
            try { h.set_lockable(true); } catch (Throwable ignored) { }
            h.setTransferEnabled(false);
            h.setDataInvalid(false);
            return h;
        } catch (Throwable t) {
            log.log("createCpsHelperClone: " + stack(t));
            return null;
        } finally {
            quietClone = false;
        }
    }

    private WidgetCloneFactory unwrapCloneFactory(WidgetCloneFactory f) {
        while (f != null && "CpsCloneFactoryProxy".equals(f.getClass().getSimpleName())) {
            Object inner = field(f, "delegate");
            if (inner instanceof WidgetCloneFactory) f = (WidgetCloneFactory) inner;
            else break;
        }
        return f;
    }

    private void installCloneFactoryProxy(WidgetList wl, boolean patchExistingLut) {
        try {
            if (wl == null) return;
            WidgetCloneFactory cur = wl.getWidgetCloneFactory();
            if (cur instanceof CpsCloneFactoryProxy) {
                if (patchExistingLut) patchLutCloneFactory(wl, cur);
                return;
            }
            WidgetCloneFactory orig = unwrapCloneFactory(cur);
            if (orig == null) return;
            origCloneFactory = orig;
            CpsCloneFactoryProxy proxy = new CpsCloneFactoryProxy(orig);
            Field f = Class.forName("de.vw.mib.widgets.AbstractTemplateList").getDeclaredField("widgetCloneFactory");
            f.setAccessible(true);
            f.set(wl, proxy);
            if (patchExistingLut) patchLutCloneFactory(wl, proxy);
        } catch (Throwable t) { log.log("installCloneFactoryProxy: " + t); }
    }

    private void patchLutCloneFactory(WidgetList wl, WidgetCloneFactory proxy) {
        try {
            Object lut = fieldInHierarchy(wl, "listLUT");
            if (lut == null) return;
            Field f = Class.forName("de.vw.mib.widgets.list.lut.AbstractListLUT").getDeclaredField("widgetCloneFactory");
            f.setAccessible(true);
            f.set(lut, proxy);
        } catch (Throwable t) { log.log("patchLutCloneFactory: " + t); }
    }

    private void removeCloneFactoryProxy() {
        try {
            if (list == null) return;
            WidgetCloneFactory cur = list.getWidgetCloneFactory();
            WidgetCloneFactory orig = unwrapCloneFactory(cur);
            if (cur != orig) {
                Field f = Class.forName("de.vw.mib.widgets.AbstractTemplateList").getDeclaredField("widgetCloneFactory");
                f.setAccessible(true);
                f.set(list, orig);
                patchLutCloneFactory(list, orig);
            }
        } catch (Throwable t) { log.log("removeCloneFactoryProxy: " + t); }
    }

    private void unwrapForeignTransferProxy() {
        try {
            if (list == null) return;
            ListItemTransfer cur = list.getListItemTransfer();
            if (cur != null && "CpsTransferProxy".equals(cur.getClass().getSimpleName())) {
                Object outer = field(cur, "this$0");
                Object orig = outer != null ? field(outer, "origTransfer") : null;
                if (orig instanceof ListItemTransfer) {
                    list.setListItemTransfer((ListItemTransfer) orig);
                    log.log("unwrapped previous build's CpsTransferProxy");
                }
            }
        } catch (Throwable t) { log.log("unwrapForeignTransferProxy: " + t); }
    }

    private void onViewActivatedSync() {
        try {
            if (view == null) return;
            for (WidgetModel it : items) fixListItem((ListItem) it);
            rearmClicks();
            reassertContent();
            repaintAll();
        } catch (Throwable t) { log.log("onViewActivatedSync: " + stack(t)); }
    }

    private void onViewActivated() {
        onViewActivatedSync();
        if (dispatcher instanceof Invoker) {
            ((Invoker) dispatcher).invoke(this::onViewActivatedSync);
        }
    }

    private void prepareListRow(WidgetModel row) {
        try {
            if (row instanceof ListItemModel) {
                ListItemModel m = (ListItemModel) row;
                m.set_existenceFlags(new boolean[]{true});
                m.setTransferEnabled(false);
                m.setDataInvalid(false);
                try { m.set_selectable(false); } catch (Throwable ignored) { }
                try { m.set_lockable(true); } catch (Throwable ignored) { }
                try { m.set_draggable(false); } catch (Throwable ignored) { }
                try { m.setListItemControl(null); } catch (Throwable ignored) { }
            }
            row.set_visible(true);
            row.set_alpha(255);
            row.set_availableInVariant(true);
        } catch (Throwable t) { log.log("prepareListRow: " + t); }
    }

    private void resetValidationShadow() {
        try {
            Field f = Class.forName("de.vw.mib.widgets.AbstractTemplateList").getDeclaredField("validationShadow");
            f.setAccessible(true);
            int v = f.getInt(list);
            if (v != 0) { f.setInt(list, 0); log.log("validationShadow reset from " + v); }
        } catch (Throwable t) { log.log("resetValidationShadow: " + t); }
    }

    private void registerListItems() {
        try {
            Class<?> c = Class.forName("de.vw.mib.widgets.AbstractTemplateList");
            Method m = c.getDeclaredMethod("registerListItemChangedHandler", WidgetModel[].class);
            m.setAccessible(true);
            m.invoke(list, (Object) list.getChildren());
        } catch (Throwable t) { log.log("registerListItems: " + t); }
    }

    private void resetListLUT() {
        try {
            Class<?> c = Class.forName("de.vw.mib.widgets.AbstractTemplateList");
            Method m = c.getDeclaredMethod("initListLUT");
            m.setAccessible(true);
            m.invoke(list);
        } catch (Throwable t) { log.log("resetListLUT: " + t); }
    }

    private void fullValidate() {
        try {
            try { list.invalidateList(FULL_VALIDATE_FLAGS); } catch (Throwable ignored) { }
            list.validateList();
        } catch (Throwable t) { log.log("validateList: " + stack(t)); }
    }

    private boolean rowsInList() {
        if (list == null) return false;
        WidgetModel[] ch = list.getChildren();
        for (WidgetModel r : new WidgetModel[]{titleRow, enabledRow, modeRow, etaRow}) {
            if (r == null) return false;
            boolean found = false;
            for (WidgetModel c : ch) if (c == r) { found = true; break; }
            if (!found) return false;
        }
        return true;
    }

    /** Insert the 4 rows at the front of the WidgetList template array and rebuild its LUT. */
    private void insertRowsIntoList() {
        try {
            if (list == null) return;
            installCloneFactoryProxy(list, true);
            WidgetModel[] cur = list.getChildren();
            List<WidgetModel> next = new ArrayList<>();
            next.add(titleRow); next.add(enabledRow); next.add(modeRow); next.add(etaRow);
            for (WidgetModel c : cur) if (!isCps(c)) next.add(c);
            list.setChildren(next.toArray(new WidgetModel[0]));
            registerListItems();
            resetValidationShadow();
            fullValidate();
            try { list.performLayout(); } catch (Throwable ignored) { }
            fullValidate();
            applyEnabled();
        } catch (Throwable t) { log.log("insertRowsIntoList: " + stack(t)); }
    }

    /** Remove any rows previously injected into the WidgetList children and restore native state. */
    private void restoreNativeListState() {
        try {
            if (list == null) return;
            unwrapForeignTransferProxy();
            // undo padding + scroll type from the padding-overlay experiment if still present
            Insets p = list.get_padding();
            if (p != null && p.top >= SECTION_H) {
                list.set_padding(new Insets(p.top - SECTION_H, p.left, p.bottom, p.right));
                if (list.get_scrollTypeTouch() == 2) list.set_scrollTypeTouch(0);
                log.log("restored native padding/scrollType");
            }
            WidgetModel[] cur = list.getChildren();
            List<WidgetModel> next = new ArrayList<>();
            boolean any = false;
            for (WidgetModel c : cur) { if (isCps(c)) any = true; else next.add(c); }
            if (any) {
                list.setChildren(next.toArray(new WidgetModel[0]));
                registerListItems();
                log.log("stripped injected rows from WidgetList children");
            }
            int origH = Math.max(ROW_H, listContainer.get_height() - 7);
            boolean changed = false;
            if (list.get_y() != 0) { list.set_y(0); changed = true; }
            if (list.get_height() != origH) { list.set_height(origH); changed = true; }
            WidgetModel mask = byName(list, "ListMask");
            if (mask != null && mask.get_height() != origH) { mask.set_height(origH); changed = true; }
            WidgetModel sb = byName(list, "Scrollbar");
            if (sb != null) {
                if (sb.get_height() != origH) { sb.set_height(origH); changed = true; }
                WidgetModel bg = byName(sb, "Background");
                if (bg != null && bg.get_height() != origH) { bg.set_height(origH); changed = true; }
            }
            resetValidationShadow();
            if (any || changed) {
                fullValidate();
                try { list.performLayout(); } catch (Throwable ignored) { }
                fullValidate();
            }
        } catch (Throwable t) { log.log("restoreNativeListState: " + stack(t)); }
    }

    private void removeRowsFromList() {
        try {
            if (list == null) return;
            WidgetModel[] cur = list.getChildren();
            List<WidgetModel> next = new ArrayList<>();
            boolean any = false;
            for (WidgetModel c : cur) { if (isCps(c)) any = true; else next.add(c); }
            if (any) {
                list.setChildren(next.toArray(new WidgetModel[0]));
                registerListItems();
                resetValidationShadow();
                fullValidate();
                try { list.performLayout(); } catch (Throwable ignored) { }
                fullValidate();
            }
            restoreNativeListState();
            removeCloneFactoryProxy();
        } catch (Throwable t) { log.log("removeRowsFromList: " + stack(t)); }
    }

    // ----------------------------------------------------------- state

    private void selectMode(int idx) {
        if (!clusterEnabled) return;
        if (idx < 0 || idx >= MODES.length) return;
        try {
            mode = MODES[idx];
            log.log("MODE -> " + mode);
            setText(byName(modeButton, "Right"), label(mode));
            applyTicks();
            Files.write(Paths.get(modePath), (mode + "\n").getBytes("UTF-8"));
            closeDropdown();
            repaintAll();
        } catch (Throwable t) { log.log("selectMode failed: " + stack(t)); }
    }

    private void closeDropdown() {
        try {
            WidgetController c = modeButton.getController();
            Method m = c.getClass().getMethod("fire_closeDropDown");
            m.setAccessible(true);
            m.invoke(c);
        } catch (Throwable t) { log.log("closeDropdown: " + t); }
    }

    private void alignDropdown() {
        try {
            int h = dropDown.get_height();
            if (h <= 0) {                       // layout not applied yet: retry in ~50 ms
                if (alignTry++ < 10) scheduleAlign();
                return;
            }
            // modeRow lives in the list container; dropDown in the view-root overlay.
            // The controller anchors the popup at the button's absolute y; when the
            // row sits near the bottom of the page that pushes the options off-screen,
            // so flip the popup above the row when it would overflow the view.
            int screenH = view.get_height();
            int target = modeRow.getAbsY();
            if (target + h > screenH) target = Math.max(0, modeRow.getAbsY() - h);
            int delta = target - dropDown.getAbsY();
            if (delta != 0) {
                ((DropDownModel) dropDown).set_yOffset(((DropDownModel) dropDown).get_yOffset() + delta);
                dropDown.set_y(dropDown.get_y() + delta);
            }
        } catch (Throwable t) { log.log("alignDropdown: " + t); }
    }

    private void scheduleAlign() {
        try {
            alignSched.schedule(() -> {
                try {
                    ((Invoker) dispatcher).invoke(() -> {
                        try { if (dropDown != null && dropDown.is_visible()) alignDropdown(); } catch (Throwable ignored) { }
                    });
                } catch (Throwable ignored) { }
            }, 50, TimeUnit.MILLISECONDS);
        } catch (Throwable ignored) { }
    }

    private void applyTicks() {
        for (int i = 0; i < itemBoxes.size(); i++) {
            WidgetModel b = itemBoxes.get(i);
            if (!(b instanceof StaticImageModel)) continue;
            Image img = MODES[i].equals(mode) ? boxOn.get(i) : boxOff.get(i);
            if (img != null) ((StaticImageModel) b).set_image(img);
        }
    }

    private void applyEta() {
        try {
            if (etaBox instanceof StaticImageModel) ((StaticImageModel) etaBox).set_image(eta ? etaOn : etaOff);
        } catch (Throwable ignored) { }
    }

    private void setRowDisabledLook(WidgetModel row, boolean en) {
        if (row == null) return;
        int fgAlpha = en ? 255 : DISABLED_ALPHA;
        int bgAlpha = en ? 255 : 210;
        row.set_enabled(en);
        row.set_alpha(255);
        for (String name : new String[]{"ScaleImage", "Background"}) {
            WidgetModel w = byName(row, name);
            if (w != null) w.set_alpha(bgAlpha);
        }
        for (String name : new String[]{"TextLabel", "Left", "Right", "Separator",
                                        "CPS_EtaGlow", "DropDownArrowGlowContainer"}) {
            WidgetModel w = byName(row, name);
            if (w != null) w.set_alpha(fgAlpha);
        }
    }

    private void applyEnabled() {
        try {
            if (enabledBox instanceof StaticImageModel)
                ((StaticImageModel) enabledBox).set_image(clusterEnabled ? enabledOn : enabledOff);
            setRowDisabledLook(modeRow, clusterEnabled);
            if (modeButton != null) {
                modeButton.set_enabled(clusterEnabled);
                if (modeButton instanceof AbstractButtonModel)
                    ((AbstractButtonModel) modeButton).set_interactive(clusterEnabled);
            }
            setRowDisabledLook(etaRow, clusterEnabled);
            if (etaRow != null) {
                WidgetModel eb = find(etaRow, w -> w instanceof AbstractButtonModel);
                if (eb != null) {
                    eb.set_enabled(clusterEnabled);
                    if (eb instanceof AbstractButtonModel) ((AbstractButtonModel) eb).set_interactive(clusterEnabled);
                }
            }
            if (!clusterEnabled) closeDropdown();
        } catch (Throwable t) { log.log("applyEnabled: " + t); }
    }

    private void toggleEnabled() {
        try {
            clusterEnabled = !clusterEnabled;
            applyEnabled();
            Files.write(Paths.get(enabledPath), ((clusterEnabled ? "on" : "off") + "\n").getBytes("UTF-8"));
            repaintAll();
            log.log("CLUSTER_MAP -> " + (clusterEnabled ? "on" : "off"));
        } catch (Throwable t) { log.log("toggleEnabled failed: " + stack(t)); }
    }

    private void toggleEta() {
        if (!clusterEnabled) return;
        try {
            eta = !eta;
            applyEta();
            Files.write(Paths.get(etaPath), ((eta ? "on" : "off") + "\n").getBytes("UTF-8"));
            repaintAll();
            log.log("ETA -> " + (eta ? "on" : "off"));
        } catch (Throwable t) { log.log("toggleEta failed: " + stack(t)); }
    }

    // ------------------------------------------------------------- restore

    private void restoreNow() throws Throwable {
        Object desktop = svc("de.vw.mib.desktop.DesktopManager");
        View v = currentViewByName(desktop, HOST_VIEW);
        if (v == null) { log.log(HOST_VIEW + " not current; nothing to restore"); return; }
        List<WidgetModel> base = new ArrayList<>();
        int viewCps = 0;
        for (WidgetModel c : v.getChildren()) { if (isCps(c)) viewCps++; else base.add(c); }
        if (viewCps > 0) v.setChildren(base.toArray(new WidgetModel[0]));
        WidgetList wl = (WidgetList) find(v, w -> w instanceof WidgetList);
        if (wl != null) {
            WidgetModel ctnw = wl.getParent();
            if (ctnw instanceof ContainerModel) {
                ContainerModel ctn = (ContainerModel) ctnw;
                List<WidgetModel> kids = new ArrayList<>();
                int ctnCps = 0;
                for (WidgetModel c : ctn.getChildren()) { if (isCps(c)) ctnCps++; else kids.add(c); }
                if (ctnCps > 0) ctn.setChildren(kids.toArray(new WidgetModel[0]));
                log.log("list container re-set: " + ctnCps + " ours removed, " + kids.size() + " native");
            }
        }
        removeRowsFromList();
        items.clear(); itemBoxes.clear(); titleRow = null; enabledRow = null; modeRow = null; etaRow = null;
        modeButton = null; dropContainer = null; dropDown = null; inactive = null;
        enabledBox = null; etaBox = null;
        v.invalidate();
        try {
            ((de.vw.mib.event.dispatcher.FrameworkEventDispatcher) dispatcher).createAndSubmitRepaintEvent();
        } catch (Throwable t) { log.log("repaint event: " + t); }
        log.log("restored: our widgets stripped, native list untouched");
    }

    // ------------------------------------------------------------ watchdog

    private void startWatchdog() {
        Thread t = new Thread(() -> {
            log.log("watchdog started periodMs=" + watchdogMs);
            while (true) {
                try { Thread.sleep(watchdogMs); } catch (InterruptedException e) { return; }
                try { ((Invoker) dispatcher).invoke(() -> { try { tick(); } catch (Throwable th) { log.log("tick: " + stack(th)); } }); }
                catch (Throwable th) { log.log("post: " + th); }
            }
        }, tag + "-watchdog");
        t.setDaemon(true);
        t.start();
    }

    private void killForeignWatchdogs(boolean all) {
        String mine = tag.replace('.', '-') + "-";
        for (int round = 0; round < 30; round++) {
            boolean any = false;
            for (Thread o : Thread.getAllStackTraces().keySet()) {
                String n = o.getName().replace('.', '-');
                if (o == Thread.currentThread() || !n.startsWith("hmilive-")) continue;
                if (!n.endsWith("-watchdog") && !n.endsWith("-killer")) continue;
                if (!all && n.startsWith(mine)) continue;
                if (!o.isAlive()) continue;
                any = true;
                try { Thread.class.getMethod("stop").invoke(o); log.log("killed " + o.getName()); } catch (Throwable ignored) { }
            }
            if (!any) { log.log("old watchdogs gone"); return; }
            try { Thread.sleep(100); } catch (InterruptedException e) { return; }
        }
    }

    private void tick() throws Throwable {
        Object desktop = svc("de.vw.mib.desktop.DesktopManager");
        if (!donorCaptured) captureDonors(desktop);     // opportunistic: donors can be grabbed off-page
        View cur = currentViewByName(desktop, HOST_VIEW);
        if (cur == null) { if (healthy) log.log("watchdog: view absent (waiting)"); healthy = false; return; }
        if (!damaged(cur)) { healthy = true; ensurePositions(); return; }
        if (installFails >= 3) {
            if (installFails == 3) { installFails = 4; log.log("watchdog: GIVING UP after 3 failed installs"); }
            return;
        }
        if (healInPlace(cur)) { healthy = true; return; }
        log.log("watchdog: section damaged -- reinstalling");
        try {
            install();
            installFails = 0;
            repaintAll();
        } catch (Throwable th) {
            installFails++;
            log.log("watchdog: install failed (" + installFails + "/3): " + stack(th));
        }
    }

    private boolean healInPlace(View cur) {
        try {
            if (cur == null || cur != view || listContainer == null || titleRow == null || enabledRow == null || modeRow == null || etaRow == null) return false;
            installCloneFactoryProxy(list, true);
            if (!rowsInList()) {
                insertRowsIntoList();
            }
            if (titleRow.getParent() != list || enabledRow.getParent() != list
                    || modeRow.getParent() != list || etaRow.getParent() != list) return false;
            if (dropContainer == null || dropContainer.getParent() != view) return false;
            if (!(modeButton instanceof DropDownButtonModel)
                    || ((DropDownButtonModel) modeButton).get_dropDownRef() != dropDown) return false;
            for (WidgetModel it : items) fixListItem((ListItem) it);
            rearmClicks();
            reassertContent();
            repaintAll();
            if (!damaged(view)) {
                log.log("watchdog: healed in place (no rebuild)");
                return true;
            }
            return false;
        } catch (Throwable t) { log.log("healInPlace: " + stack(t)); return false; }
    }

    private void ensurePositions() {
        try {
            installCloneFactoryProxy(list, true);
            fixStockQuoteTitle();
            if (dropDown != null && dropDown.is_visible()) alignDropdown();
        } catch (Throwable ignored) { }
    }

    private void rearmClicks() {
        for (Object[] c : clickArm) {
            WidgetModel b = (WidgetModel) c[0];
            if (listeners(b) < 1) {
                try { ((Runnable) c[1]).run(); log.log("heal: re-armed " + b.get_name()); }
                catch (Throwable t) { log.log("heal rearm: " + t); }
            }
        }
    }

    private void fixStockQuoteTitle() {
        try {
            if (view == null) return;
            WidgetModel t = byName(view, "ActiveInfoDisplay_Tiitle");
            if (!(t instanceof TextAreaModel)) return;
            String s = ((TextAreaModel) t).get_text();
            if (s == null || s.length() == 0) return;
            char c0 = s.charAt(0);
            if (c0 == '\"' || c0 == '\'' || c0 == '\u201C' || c0 == '\u201D') {
                String fixed = s.substring(1);
                ((TextAreaModel) t).set_text(fixed);
                if (!quoteFixLogged) { quoteFixLogged = true; log.log("fixed stock quote in ActiveInfoDisplay_Tiitle -> " + fixed); }
            }
        } catch (Throwable t) { log.log("fixStockQuoteTitle: " + t); }
    }

    private void reassertContent() {
        try {
            setText(byName(titleRow, "MFAContent_Tiitle"), SECTION_TITLE);
            setText(byName(enabledRow, "TextLabel"), ENABLED_ROW_LABEL);
            setText(byName(modeButton, "Left"), MODE_ROW_LABEL);
            setText(byName(modeButton, "Right"), label(mode));
            setText(byName(etaRow, "TextLabel"), ETA_ROW_LABEL);
            for (int i = 0; i < items.size(); i++) setText(byName(items.get(i), "TextLabel"), LABELS[i]);
            applyTicks();
            applyEta();
            applyEnabled();
            fixStockQuoteTitle();
        } catch (Throwable t) { log.log("reassertContent: " + t); }
    }

    private boolean damaged(View cur) {
        if (cur != view || titleRow == null || enabledRow == null || modeRow == null || etaRow == null || listContainer == null) return true;
        if (!rowsInList()) return true;
        if (dropContainer == null || dropContainer.getParent() != view) return true;
        if (listeners(find(enabledRow, w -> w instanceof AbstractButtonModel)) < 1) return true;
        if (!(modeButton instanceof DropDownButtonModel)
                || ((DropDownButtonModel) modeButton).get_dropDownRef() != dropDown) return true;
        if (listeners(modeButton) < 1) return true;
        if (listeners(find(etaRow, w -> w instanceof AbstractButtonModel)) < 1) return true;
        if (items.size() != 3) return true;
        for (WidgetModel it : items) if (listeners(find(it, w -> w instanceof AbstractButtonModel)) < 1) return true;
        return false;
    }

    // ------------------------------------------------------------- helpers

    private int listeners(WidgetModel w) {
        if (w == null) return 0;
        WidgetController c = w instanceof AbstractButtonModel ? ((AbstractButtonModel) w).getController() : w.getController();
        if (c == null) return 0;
        try {
            for (Class<?> k = c.getClass(); k != null; k = k.getSuperclass()) {
                try {
                    Field f = k.getDeclaredField("outEventListeners");
                    f.setAccessible(true);
                    Object v = f.get(c);
                    return v == null ? 0 : ((Number) v.getClass().getMethod("size").invoke(v)).intValue();
                } catch (NoSuchFieldException ignored) { }
            }
        } catch (Throwable ignored) { }
        return 0;
    }

    private void armRow(WidgetModel row, String label) throws Exception {
        initWidget(row);
        fixListItem((ListItem) row);
        row.set_visible(true); row.set_enabled(true); row.set_alpha(255); row.set_availableInVariant(true);
        try { row.set_layoutable(true); } catch (Throwable ignored) { }
        if (label != null) setText(byName(row, "TextLabel"), label);
    }

    private void initWidget(WidgetModel w) { try { w.init(view); } catch (Throwable t) { log.log("init " + w.get_name() + ": " + t); } }

    private void fixListItem(ListItem li) {
        try {
            li.setAssigned(true);
            Method m = ListItem.class.getDeclaredMethod("validateAssignment", ListItem.class);
            m.setAccessible(true);
            m.invoke(li, li);
            li.setDataInvalid(false);
        } catch (Throwable t) { log.log("fixListItem: " + t); }
    }

    private void place(WidgetModel w, int x, int y, int ww, int hh) {
        w.set_layoutable(false); w.set_x(x); w.set_y(y); w.set_width(ww); w.set_height(hh);
        w.set_availableInVariant(true); w.set_enabled(true); w.set_alpha(255);
    }

    private void setText(WidgetModel w, String s) { if (w instanceof TextAreaModel) ((TextAreaModel) w).set_text(s); }

    private void hookup(WidgetModel b, Runnable action) {
        AbstractButtonModel ab = (AbstractButtonModel) b;
        ab.set_interactive(true); ab.set_enabled(true); ab.set_visible(true);
        ab.getController().addOutEventListener(new OutEventAdapter() {
            public void outHMIEventFired(String e) {
                log.log("EVENT " + b.get_name() + ": " + e);
                if ("released".equals(e)) action.run();
            }
        });
    }

    private void click(WidgetModel rowOrButton, Runnable action) {
        WidgetModel b = rowOrButton instanceof AbstractButtonModel ? rowOrButton
                : find(rowOrButton, w -> w instanceof AbstractButtonModel);
        if (b == null) { log.log("click: no button in " + (rowOrButton == null ? "null" : rowOrButton.get_name())); return; }
        hookup(b, action);
        clickArm.add(new Object[]{b, (Runnable) () -> hookup(b, action)});
    }

    private void disarmCrossfade(WidgetModel icon) {
        try {
            Class<?> staticImageClass = Class.forName("de.vw.mib.widgets.StaticImage");
            if (!staticImageClass.isInstance(icon)) return;
            Object ca = null;
            try { Field f = staticImageClass.getDeclaredField("crossfadingAnimation"); f.setAccessible(true); ca = f.get(icon); f.set(icon, null); } catch (Throwable ignored) { }
            try { Field f = staticImageClass.getDeclaredField("previousImage"); f.setAccessible(true); f.set(icon, null); } catch (Throwable ignored) { }
            try { Field f = staticImageClass.getDeclaredField("crossfadeMode"); f.setAccessible(true); f.setInt(icon, 0); } catch (Throwable ignored) { }
            if (ca != null) try { call(ca, "stop"); } catch (Throwable ignored) { }
        } catch (Throwable t) { log.log("disarmCrossfade: " + t); }
    }

    private void repaintAll() {
        view.invalidate();
        repaintTree(titleRow); repaintTree(enabledRow); repaintTree(modeRow); repaintTree(etaRow); repaintTree(dropContainer);
    }

    private void repaintTree(WidgetModel w) {
        if (w == null) return;
        if (w instanceof AbstractWidget) try { ((AbstractWidget) w).repaint(); } catch (Throwable ignored) { }
        if (w instanceof ContainerModel) {
            WidgetModel[] k = ((ContainerModel) w).getChildren();
            if (k != null) for (WidgetModel c : k) repaintTree(c);
        }
    }

    private boolean isCps(WidgetModel w) {
        String n = w.get_name();
        return n != null && (n.startsWith("CPS_") || n.equals("HMIPoC_Row"));
    }

    private boolean readEnabled() {
        try { return !"off".equals(new String(Files.readAllBytes(Paths.get(enabledPath)), "UTF-8").trim()); } catch (Throwable ignored) { }
        return true;
    }

    private String readMode() {
        try { String s = new String(Files.readAllBytes(Paths.get(modePath)), "UTF-8").trim(); for (String m : MODES) if (m.equals(s)) return m; } catch (Throwable ignored) { }
        return "off";
    }

    private boolean readEta() {
        try { return "on".equals(new String(Files.readAllBytes(Paths.get(etaPath)), "UTF-8").trim()); } catch (Throwable ignored) { }
        return false;
    }

    private static String label(String m) { for (int i = 0; i < MODES.length; i++) if (MODES[i].equals(m)) return LABELS[i]; return "Off"; }

    /** Stock checkbox pair (628 empty / 627 ticked) from any donor image. */
    private Image[] checkboxImages(Image donor) {
        try {
            ScaleImage d = donor.getDayImage(), n = donor.getNightImage();
            ScaleImage dOff = (ScaleImage) d.clone(); dOff.setImageId(BOX_OFF); dOff.setImageId2(-1);
            ScaleImage nOff = n != null ? (ScaleImage) n.clone() : null; if (nOff != null) { nOff.setImageId(BOX_OFF); nOff.setImageId2(-1); }
            ScaleImage dOn = (ScaleImage) d.clone(); dOn.setImageId(BOX_ON); dOn.setImageId2(-1);
            ScaleImage nOn = n != null ? (ScaleImage) n.clone() : null; if (nOn != null) { nOn.setImageId(BOX_ON); nOn.setImageId2(-1); }
            return new Image[]{new Image(dOff, nOff != null ? nOff : d), new Image(dOn, nOn != null ? nOn : d)};
        } catch (Throwable t) { log.log("checkboxImages: " + t); return new Image[]{null, null}; }
    }

    private static Color tint(int rgb) {
        Color4b c = new Color4b(rgb >> 16, (rgb >> 8) & 0xff, rgb & 0xff, 0xff);
        Color4b w = new Color4b(0xff, 0xff, 0xff, 0xff);
        return new Color(c, c, w, w, false);
    }

    // --------------------------------------------------------------- finders

    private static WidgetModel find(WidgetModel r, Predicate<WidgetModel> p) {
        if (r == null) return null;
        if (p.test(r)) return r;
        if (r instanceof ContainerModel) {
            WidgetModel[] k = ((ContainerModel) r).getChildren();
            if (k != null) for (WidgetModel c : k) { WidgetModel f = find(c, p); if (f != null) return f; }
        }
        return null;
    }

    private static WidgetModel byName(WidgetModel r, String n) { return find(r, w -> n.equals(w.get_name())); }

    private Object svc(String name) throws Throwable {
        Object ref = call(bc, "getServiceReference", name);
        return ref == null ? null : call(bc, "getService", ref);
    }

    private static Object field(Object t, String name) {
        if (t == null) return null;
        for (Class<?> c = t.getClass(); c != null; c = c.getSuperclass()) {
            try { Field f = c.getDeclaredField(name); f.setAccessible(true); return f.get(t); }
            catch (NoSuchFieldException e) { }
            catch (Throwable e) { return null; }
        }
        return null;
    }

    private static Object fieldInHierarchy(Object o, String name) {
        if (o == null) return null;
        for (Class<?> c = o.getClass(); c != null; c = c.getSuperclass()) {
            try { Field f = c.getDeclaredField(name); f.setAccessible(true); return f.get(o); }
            catch (NoSuchFieldException ignored) { }
            catch (Throwable t) { return null; }
        }
        return null;
    }

    private static Method findMethodInHierarchy(Class<?> c, String name, int arity) {
        for (; c != null; c = c.getSuperclass()) {
            for (Method m : c.getDeclaredMethods()) {
                if (m.getName().equals(name) && m.getParameterTypes().length == arity) return m;
            }
        }
        return null;
    }

    private static Object call(Object t, String name, Object... a) throws Throwable {
        for (Method m : t.getClass().getMethods()) {
            Class<?>[] pt = m.getParameterTypes();
            if (!m.getName().equals(name) || pt.length != a.length) continue;
            boolean ok = true;
            for (int i = 0; i < pt.length; i++) {
                Class<?> boxed = pt[i].isPrimitive() ? box(pt[i]) : pt[i];
                if (a[i] != null && !boxed.isInstance(a[i])) { ok = false; break; }
            }
            if (!ok) continue;
            try { return m.invoke(t, a); }
            catch (InvocationTargetException it) { throw it.getCause() != null ? it.getCause() : it; }
        }
        throw new NoSuchMethodException(t.getClass().getName() + "." + name + "/" + a.length);
    }

    private static Class<?> box(Class<?> p) {
        if (p == int.class) return Integer.class;
        if (p == long.class) return Long.class;
        if (p == boolean.class) return Boolean.class;
        if (p == float.class) return Float.class;
        if (p == double.class) return Double.class;
        if (p == short.class) return Short.class;
        if (p == byte.class) return Byte.class;
        if (p == char.class) return Character.class;
        return p;
    }

    static String stack(Throwable t) {
        java.io.StringWriter sw = new java.io.StringWriter();
        t.printStackTrace(new java.io.PrintWriter(sw));
        String s = sw.toString();
        return s.length() > 1500 ? s.substring(0, 1500) : s;
    }

    // ---------------------------------------------------------- clone engine
    // No widget factory API: "reuse native code" = deep-clone a live donor
    // (params fields copied reflectively, widget refs rebound through an
    // identity map, controller/UI classes recreated).

    private WidgetModel clone(WidgetModel donor, String name) throws Exception {
        IdentityHashMap<WidgetModel, WidgetModel> m = new IdentityHashMap<>();
        alloc(donor, m);
        init(donor, m, Collections.newSetFromMap(new IdentityHashMap<WidgetModel, Boolean>()), name);
        return m.get(donor);
    }

    private WidgetModel cloneAsCpsRow(WidgetModel donor, String name) throws Exception {
        IdentityHashMap<WidgetModel, WidgetModel> m = new IdentityHashMap<>();
        allocCpsRoot(donor, m);
        init(donor, m, Collections.newSetFromMap(new IdentityHashMap<WidgetModel, Boolean>()), name);
        return m.get(donor);
    }

    /** Two roots cloned in ONE map so live cross-references (button <-> dropdown,
     *  etc.) are rebound to the cloned counterparts. */
    private WidgetModel[] clonePair(WidgetModel a, String an, WidgetModel b, String bn) throws Exception {
        IdentityHashMap<WidgetModel, WidgetModel> m = new IdentityHashMap<>();
        alloc(a, m); alloc(b, m);
        Set<WidgetModel> done = Collections.newSetFromMap(new IdentityHashMap<WidgetModel, Boolean>());
        init(a, m, done, an); init(b, m, done, bn);
        return new WidgetModel[]{m.get(a), m.get(b)};
    }

    private WidgetModel[] clonePairAsCpsRow(WidgetModel a, String an, WidgetModel b, String bn) throws Exception {
        IdentityHashMap<WidgetModel, WidgetModel> m = new IdentityHashMap<>();
        allocCpsRoot(a, m); alloc(b, m);
        Set<WidgetModel> done = Collections.newSetFromMap(new IdentityHashMap<WidgetModel, Boolean>());
        init(a, m, done, an); init(b, m, done, bn);
        return new WidgetModel[]{m.get(a), m.get(b)};
    }

    private void allocCpsRoot(WidgetModel s, Map<WidgetModel, WidgetModel> m) throws Exception {
        if (s == null || m.containsKey(s)) return;
        m.put(s, new CpsListItem());
        if (s instanceof ContainerModel) {
            WidgetModel[] k = ((ContainerModel) s).getChildren();
            if (k != null) for (WidgetModel c : k) alloc(c, m);
        }
    }

    private void alloc(WidgetModel s, Map<WidgetModel, WidgetModel> m) throws Exception {
        if (s == null || m.containsKey(s)) return;
        m.put(s, (WidgetModel) s.getClass().getConstructor().newInstance());
        if (s instanceof ContainerModel) {
            WidgetModel[] k = ((ContainerModel) s).getChildren();
            if (k != null) for (WidgetModel c : k) alloc(c, m);
        }
    }

    private void init(WidgetModel s, Map<WidgetModel, WidgetModel> m, Set<WidgetModel> done, String name) throws Exception {
        if (s == null || !done.add(s)) return;
        WidgetModel t = m.get(s);
        t.init(params(s, m), name != null ? name : s.get_name(), 0);
        if (s instanceof AbstractWidget) {
            WidgetUI ui = ((AbstractWidget) s).getUI();
            if (ui != null) {
                try { ((AbstractWidget) t).setUI((WidgetUI) ui.getClass().getDeclaredConstructor().newInstance()); }
                catch (Throwable tt) { log.log("clone UI " + ui.getClass().getSimpleName() + ": " + tt); }
            }
            WidgetController c = ((AbstractWidget) s).getController();
            if (c != null) {
                try { ((AbstractWidget) t).setController((WidgetController) c.getClass().getDeclaredConstructor().newInstance()); }
                catch (Throwable tt) { log.log("clone controller " + c.getClass().getSimpleName() + ": " + tt); }
            }
        }
        if (s instanceof ContainerModel) {
            WidgetModel[] k = ((ContainerModel) s).getChildren();
            if (k != null) {
                for (WidgetModel c : k) init(c, m, done, null);
                WidgetModel[] n = new WidgetModel[k.length];
                for (int i = 0; i < k.length; i++) n[i] = m.get(k[i]);
                ((ContainerModel) t).setChildren(n);
            }
        }
    }

    private WidgetParams params(WidgetModel s, Map<WidgetModel, WidgetModel> m) throws Exception {
        Class<?> wc = s.getClass();
        while (wc != null && !wc.getName().startsWith("de.vw.mib.widgets.")) wc = wc.getSuperclass();
        String simple = wc != null ? wc.getSimpleName() : s.getClass().getSimpleName();
        Class<?> pt;
        try { pt = Class.forName("de.vw.mib.widgets.params." + simple + "Params"); }
        catch (ClassNotFoundException e) { pt = Class.forName("generated.de.vw.mib.widgets.params." + simple + "Params"); }
        WidgetParams p = (WidgetParams) pt.getConstructor().newInstance();
        for (Field f : pt.getFields()) {
            if (Modifier.isStatic(f.getModifiers()) || "generated".equals(f.getName())) continue;
            Method g = getter(s.getClass(), f.getName());
            if (g == null) continue;
            Object v;
            try { v = g.invoke(s); } catch (Throwable ignored) { continue; }
            try { f.set(p, rebind(v, m)); } catch (Throwable ignored) { }
        }
        return p;
    }

    private static Method getter(Class<?> c, String f) {
        try { return c.getMethod("get_" + f); } catch (NoSuchMethodException e) { }
        try { return c.getMethod("is_" + f); } catch (NoSuchMethodException e) { }
        return null;
    }

    private Object rebind(Object v, Map<WidgetModel, WidgetModel> m) {
        if (v == null) return null;
        if (v instanceof WidgetModel) {
            WidgetModel r = m.get(v);
            if (r == null && v instanceof InactiveAreaModel) return v;
            if (r == null && !quietClone) log.log("clone: dropped external ref " + ((WidgetModel) v).get_name());
            return r;
        }
        if (v.getClass().isArray()) {
            Object o = Array.newInstance(v.getClass().getComponentType(), Array.getLength(v));
            for (int i = 0; i < Array.getLength(v); i++) Array.set(o, i, rebind(Array.get(v, i), m));
            return o;
        }
        return v;
    }
}
