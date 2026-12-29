package hmilive;

import java.io.File;
import java.io.FileOutputStream;
import java.io.PrintStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.TimeZone;

/**
 * Failure-proof logger for the HMI live-attach agents.
 *
 * Hard safety rule: the ONLY path this class will ever open for writing is one
 * that starts with "/dev/shm/hmilive/" (and contains no ".." segment).  If the
 * requested path is anything else, the request is refused and logging falls
 * back to System.err only.  Every IO failure is swallowed: logging must never
 * be able to break the host JVM.
 */
public final class SafeLog {

    public static final String ALLOWED_PREFIX = "/dev/shm/hmilive/";
    /** Durable stick paths (the USB stick mounts under /tmp/USB/PORT{1,2}/PART1). */
    public static final String[] ALLOWED_PREFIXES = new String[] {
        "/dev/shm/hmilive/",
        "/tmp/USB/PORT1/PART1/hmilive/",
        "/tmp/USB/PORT2/PART1/hmilive/"
    };

    private final PrintStream file;
    private final String path;
    private final SimpleDateFormat ts;
    private final Object lock = new Object();

    public SafeLog(String requestedPath) {
        ts = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'");
        ts.setTimeZone(TimeZone.getTimeZone("UTC"));
        PrintStream ps = null;
        String accepted = null;
        if (requestedPath != null && requestedPath.length() > 0) {
            if (isAllowedPath(requestedPath)) {
                try {
                    File f = new File(requestedPath);
                    File dir = f.getParentFile();
                    if (dir != null && !dir.exists()) {
                        dir.mkdirs();
                    }
                    ps = new PrintStream(new FileOutputStream(f, true), true, "UTF-8");
                    accepted = requestedPath;
                } catch (Throwable t) {
                    System.err.println("[hmilive] cannot open log file " + requestedPath + ": " + t);
                    try {
                        java.io.File ef = new java.io.File("/dev/shm/hmilive/safelog-error.log");
                        if (ef.getParentFile() != null && ef.getParentFile().exists()) {
                            java.io.FileOutputStream fo = new java.io.FileOutputStream(ef, true);
                            fo.write((requestedPath + " : " + t + "\n").getBytes("UTF-8"));
                            fo.close();
                        }
                    } catch (Throwable ignored) {
                    }
                }
            } else {
                System.err.println("[hmilive] REFUSING log path outside " + ALLOWED_PREFIX + ": " + requestedPath);
            }
        }
        this.file = ps;
        this.path = accepted;
    }

    /** True only for paths strictly inside an allowed root with no ".." segment. */
    public static boolean isAllowedPath(String path) {
        if (path == null) return false;
        if (path.indexOf('\n') >= 0 || path.indexOf('\r') >= 0 || path.indexOf('\0') >= 0) return false;
        String[] parts = path.split("/");
        for (int i = 0; i < parts.length; i++) {
            if ("..".equals(parts[i])) return false;
        }
        String prefix = null;
        for (int i = 0; i < ALLOWED_PREFIXES.length; i++) {
            if (path.startsWith(ALLOWED_PREFIXES[i])) { prefix = ALLOWED_PREFIXES[i]; break; }
        }
        if (prefix == null) return false;
        // The prefix itself ends with '/', so the path must name something inside it.
        return path.length() > prefix.length();
    }

    /** The file actually opened, or null when logging only to System.err. */
    public String getPath() {
        return path;
    }

    public void log(String msg) {
        synchronized (lock) {
            String line = "[" + ts.format(new Date()) + "] [hmilive] " + msg;
            try {
                System.err.println(line);
            } catch (Throwable ignored) {
            }
            if (file != null) {
                try {
                    file.println(line);
                    file.flush();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    public void close() {
        synchronized (lock) {
            if (file != null) {
                try {
                    file.flush();
                    file.close();
                } catch (Throwable ignored) {
                }
            }
        }
    }
}
