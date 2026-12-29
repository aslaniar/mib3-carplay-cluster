package hmilive.cps;

import java.lang.instrument.Instrumentation;

/** "Carplay Settings" agent.  Package is build-stamped (hmilive.cps<STAMP>)
 *  because the HMI JVM caches agent classes forever -- always attach the
 *  jar you just built.  Args pass through to UiImpl (--log, --restore, ...). */
public final class UiAgent {
    public static void agentmain(String args, Instrumentation inst) {
        final String a = args == null ? "" : args;
        final String tag = UiAgent.class.getPackage().getName();
        Thread t = new Thread(() -> {
            try { new UiImpl(a).run(); }
            catch (Throwable th) { System.err.println("[" + tag + "] fatal: " + th); }
        }, tag);
        t.setDaemon(true);
        t.start();
    }
}
