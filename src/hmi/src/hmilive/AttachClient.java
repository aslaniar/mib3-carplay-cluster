package hmilive;

import com.sun.tools.attach.AgentInitializationException;
import com.sun.tools.attach.AgentLoadException;
import com.sun.tools.attach.AttachNotSupportedException;
import com.sun.tools.attach.VirtualMachine;
import com.sun.tools.attach.VirtualMachineDescriptor;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.List;

/**
 * Tiny attach client for the RAM-only HMI live-attach kit.
 *
 * Runs on the unit with the unit's own JDK:
 *   /lge/hmi/jvm/bin/java -Djava.library.path=/lge/hmi/jvm/lib/aarch64 \
 *       -cp /dev/shm/hmilive/attach-client.jar:/lge/hmi/jvm/lib/tools.jar \
 *       hmilive.AttachClient <pid> <agent-jar> [agent args...]
 *
 * or:
 *   ... hmilive.AttachClient list
 *
 * Writes nothing to disk.  If the agent args contain "--log <path>" (a path
 * under /dev/shm/hmilive/), the client waits for the agent's DONE marker in
 * that log (max 20 s, or --wait-ms N).  Otherwise it waits 1.5 s so the async
 * agent thread gets time to run, then exits 0.
 */
public final class AttachClient {

    private static final long DEFAULT_WAIT_NO_LOG_MS = 1500L;
    private static final long DEFAULT_WAIT_LOG_MS = 20000L;

    private AttachClient() {
    }

    public static void main(String[] args) {
        if (args.length == 1 && ("list".equals(args[0]) || "--list".equals(args[0]))) {
            list();
            return;
        }
        if (args.length < 2) {
            usage();
            System.exit(2);
        }

        String pid = args[0];
        String agentJar = args[1];
        StringBuilder sb = new StringBuilder();
        for (int i = 2; i < args.length; i++) {
            if (sb.length() > 0) sb.append(' ');
            sb.append(args[i]);
        }
        String agentArgs = sb.toString();

        if (!isNumeric(pid)) {
            err("pid is not numeric: " + pid);
            usage();
            System.exit(2);
        }
        File jar = new File(agentJar);
        if (!jar.isFile() || !jar.canRead()) {
            err("agent jar missing or not readable: " + agentJar);
            System.exit(2);
        }

        String logPath = extractLogPath(agentArgs);
        long waitMs = extractWaitMs(agentArgs, logPath != null ? DEFAULT_WAIT_LOG_MS : DEFAULT_WAIT_NO_LOG_MS);

        VirtualMachine vm = null;
        try {
            System.out.println("[AttachClient] attaching to pid " + pid + " with agent " + agentJar);
            vm = VirtualMachine.attach(pid);
            System.out.println("[AttachClient] attached; target java.version=" + safeProp(vm, "java.version")
                    + " java.home=" + safeProp(vm, "java.home"));
            long t0 = System.currentTimeMillis();
            vm.loadAgent(agentJar, agentArgs);
            System.out.println("[AttachClient] loadAgent returned after " + (System.currentTimeMillis() - t0)
                    + " ms (agent work continues asynchronously in the target JVM)");
        } catch (Throwable t) {
            err("ATTACH FAILED: " + t.getClass().getName() + ": " + t.getMessage());
            if (t instanceof AttachNotSupportedException) {
                err("hint: no attach provider / target attach disabled; check tools.jar on the classpath,");
                err("      -Djava.library.path pointing at libattach.so, and that the target JVM does not run");
                err("      with -XX:+DisableAttachMechanism (recon.sh checks this).");
            } else if (t instanceof AgentLoadException) {
                err("hint: target could not load the agent jar (file unreadable by the target's SMACK label,");
                err("      or bad manifest / missing Agent-Class).");
            } else if (t instanceof AgentInitializationException) {
                err("hint: agentmain threw or refused; returnValue=" + ((AgentInitializationException) t).returnValue());
            } else if (t instanceof IOException) {
                err("hint: check /tmp permissions/ownership, /tmp/.java_pid<pid>, and SMACK access to the");
                err("      target label (recon.sh prints labels and /tmp state).");
            }
            t.printStackTrace(System.err);
            System.exit(1);
        } finally {
            if (vm != null) {
                try {
                    vm.detach();
                } catch (Throwable ignored) {
                }
            }
        }

        if (logPath != null) {
            System.out.println("[AttachClient] waiting up to " + waitMs + " ms for DONE marker in " + logPath);
            File f = new File(logPath);
            long deadline = System.currentTimeMillis() + waitMs;
            while (System.currentTimeMillis() < deadline) {
                if (f.isFile() && f.length() > 0 && tailContainsDone(f)) {
                    System.out.println("[AttachClient] DONE marker seen in " + logPath);
                    System.exit(0);
                }
                try {
                    Thread.sleep(150L);
                } catch (InterruptedException ie) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            err("WARN: DONE marker not seen within " + waitMs + " ms in " + logPath + " (check the log and the target)");
            System.exit(3);
        } else {
            sleepQuietly(waitMs);
            System.exit(0);
        }
    }

    private static void list() {
        try {
            List<VirtualMachineDescriptor> vms = VirtualMachine.list();
            System.out.println("[AttachClient] attachable JVMs: " + vms.size());
            for (VirtualMachineDescriptor d : vms) {
                System.out.println("  pid=" + d.id() + "  displayName=" + d.displayName());
            }
        } catch (Throwable t) {
            err("list failed: " + t.getClass().getName() + ": " + t.getMessage());
            System.exit(1);
        }
    }

    private static void usage() {
        System.err.println("usage: hmilive.AttachClient <pid> <agent.jar> [agent args...]");
        System.err.println("       hmilive.AttachClient list");
        System.err.println("example agent args: --log /dev/shm/hmilive/probe.log");
    }

    private static void err(String msg) {
        System.err.println("[AttachClient] " + msg);
    }

    private static boolean isNumeric(String s) {
        if (s == null || s.length() == 0) return false;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    private static String safeProp(VirtualMachine vm, String key) {
        try {
            java.util.Properties p = vm.getSystemProperties();
            return p == null ? "?" : String.valueOf(p.getProperty(key));
        } catch (Throwable t) {
            return "?";
        }
    }

    /** Finds "--log <path>" (or "--log=<path>") in the joined agent args. */
    private static String extractLogPath(String agentArgs) {
        if (agentArgs == null) return null;
        String[] tok = agentArgs.trim().length() == 0 ? new String[0] : agentArgs.trim().split("\\s+");
        for (int i = 0; i < tok.length; i++) {
            String t = tok[i];
            String candidate = null;
            if ("--log".equals(t) && i + 1 < tok.length) {
                candidate = tok[i + 1];
            } else if (t.startsWith("--log=")) {
                candidate = t.substring("--log=".length());
            }
            if (candidate != null) {
                if (SafeLog.isAllowedPath(candidate)) return candidate;
                return null;
            }
        }
        return null;
    }

    private static long extractWaitMs(String agentArgs, long dflt) {
        if (agentArgs == null) return dflt;
        String[] tok = agentArgs.trim().length() == 0 ? new String[0] : agentArgs.trim().split("\\s+");
        for (int i = 0; i < tok.length; i++) {
            if ("--wait-ms".equals(tok[i]) && i + 1 < tok.length) {
                try {
                    long v = Long.parseLong(tok[i + 1]);
                    if (v >= 0 && v <= 120000L) return v;
                } catch (Throwable ignored) {
                }
            }
        }
        return dflt;
    }

    private static boolean tailContainsDone(File f) {
        FileInputStream in = null;
        try {
            long len = f.length();
            long start = Math.max(0L, len - 8192L);
            in = new FileInputStream(f);
            long skipped = 0L;
            while (skipped < start) {
                long s = in.skip(start - skipped);
                if (s <= 0L) break;
                skipped += s;
            }
            byte[] buf = new byte[8192];
            int n = 0;
            int r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) {
                n += r;
            }
            String tail = new String(buf, 0, n, "UTF-8");
            return tail.indexOf("DONE") >= 0;
        } catch (Throwable t) {
            return false;
        } finally {
            if (in != null) {
                try {
                    in.close();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static void sleepQuietly(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException ie) {
            Thread.currentThread().interrupt();
        }
    }
}
