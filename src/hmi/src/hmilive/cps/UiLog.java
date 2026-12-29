package hmilive.cps;

import java.io.File;
import java.io.FileOutputStream;
import java.io.PrintStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.TimeZone;

/** Stays open for the agent's life; DONE banner lets AttachClient exit 0. */
final class UiLog {
    private final PrintStream ps;
    private final SimpleDateFormat ts = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'");
    private final Object lock = new Object();
    private final String tag;

    UiLog(String requested, String tag) {
        this.tag = tag;
        ts.setTimeZone(TimeZone.getTimeZone("UTC"));
        PrintStream out = null;
        String[] paths = {requested, "/dev/shm/hmilive/cps.log"};
        for (String p : paths) {
            if (p == null || p.isEmpty() || out != null) continue;
            try {
                File f = new File(p);
                if (f.getParentFile() != null && !f.getParentFile().exists()) f.getParentFile().mkdirs();
                out = new PrintStream(new FileOutputStream(f, true), true, "UTF-8");
            } catch (Throwable ignored) { }
        }
        ps = out;
    }

    void log(String msg) {
        synchronized (lock) {
            String line = "[" + ts.format(new Date()) + "] [" + tag + "] " + msg;
            try { System.err.println(line); } catch (Throwable ignored) { }
            if (ps != null) try { ps.println(line); ps.flush(); } catch (Throwable ignored) { }
        }
    }

    void flush() { synchronized (lock) { if (ps != null) try { ps.flush(); } catch (Throwable ignored) { } } }
}
