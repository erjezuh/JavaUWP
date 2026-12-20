package banditvault.diagnostics;

import java.io.BufferedWriter;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.lang.management.ManagementFactory;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.Map;

/**
 * Startup thread sampler that ships inside the launcher's diagnostic agent.
 *
 * <p>The launcher can already see <em>when</em> the game goes quiet: every line of
 * {@code latest.log} is stamped with a millisecond offset and the largest silences
 * are ranked. What it cannot see is what the JVM was doing during a silence, because
 * a silent period by definition prints nothing. This sampler answers that: it walks
 * every live thread of the embedded JVM a few times a second, records the top frame
 * and the first frame that does not belong to the JDK, and writes the result to
 * {@code startup_profile.txt} next to the launcher logs.
 *
 * <p>Design constraints, all of them deliberate:
 *
 * <ul>
 *   <li><b>No class loading.</b> Only {@code StackTraceElement} objects the VM already
 *       produced are read, so sampling can never initialise a mod, trigger a mixin or
 *       change the class loading order being measured.
 *   <li><b>No permanent instrumentation.</b> One daemon thread, no agents on mod
 *       classes, no transformer, nothing that survives the sampling window.
 *   <li><b>Bounded output.</b> Stacks are de-duplicated into a {@code T} table and the
 *       samples reference it by id, so 3000 ticks of a 30 thread JVM stay in the low
 *       megabytes instead of hundreds.
 *   <li><b>Reported cost.</b> The time the sampler itself spends inside the VM is
 *       summed and written in the footer, so the slowdown of the instrumentation is a
 *       measured number and not a guess.
 * </ul>
 *
 * <p>File format (UTF-8, LF, every field separated by a single space, thread names
 * last because they contain spaces):
 *
 * <pre>
 * #v1 intervalMs=100 seconds=360 anchorUptimeMs=8123 anchorWallMs=1766112063123
 * T &lt;stackId&gt; &lt;top frame&gt; | &lt;owner frame&gt;
 * S &lt;wallMs&gt; &lt;state R|W|T|B|N|X&gt; &lt;stackId&gt; &lt;thread name&gt;
 * #end ticks=2400 samples=61234 overheadMs=3120 reason=deadline
 * </pre>
 *
 * <p>{@code anchorUptimeMs} is {@link java.lang.management.RuntimeMXBean#getUptime()} and
 * {@code anchorWallMs} the wall clock at the same instant; the launcher uses that pair to
 * convert the JVM uptime timestamps of {@code jvm_gc.log} and {@code jvm_classes.log} into
 * the same wall clock its own timeline uses, so all four files can be lined up without
 * guessing an offset.
 *
 * <p>Disabled with {@code -Dbanditvault.profile.seconds=0} in {@code LocalState\jvm_args.txt}.
 */
public final class StartupProfiler {
    /** Threads that carry no information about what the game is doing. */
    private static final String[] SKIPPED_THREADS = {
        "Reference Handler", "Finalizer", "Signal Dispatcher", "Common-Cleaner",
        "Notification Thread", "Attach Listener", "Service Thread", "VM Thread",
        "VM Periodic Task Thread", "Sweeper thread", "C1 CompilerThread",
        "C2 CompilerThread", "GC Thread", "G1 Conc", "G1 Service", "G1 Refine",
        "Shenandoah", "ZWorker", "ZDirector", "ZStat", "banditvault-sampler"
    };

    /** Frames that say "some JDK code is waiting", never which mod asked it to. */
    private static final String[] INFRASTRUCTURE_PREFIXES = {
        "java.", "javax.", "jdk.", "sun.", "com.sun.", "it.unimi."
    };

    private static final Object LOCK = new Object();

    private StartupProfiler() {
    }

    /** Installs the sampler. Never throws: a broken profile must not stop the game. */
    public static void install() {
        try {
            final int seconds = intProperty("banditvault.profile.seconds", 360);
            if (seconds <= 0) {
                log("PROFILER_DISABLED reason=property");
                return;
            }
            final int intervalMs = Math.max(20, intProperty("banditvault.profile.intervalMs", 100));
            final Path file = resolveFile();
            if (file == null) {
                log("PROFILER_DISABLED reason=no-path");
                return;
            }
            final BufferedWriter writer = new BufferedWriter(
                new OutputStreamWriter(new FileOutputStream(file.toFile(), false), StandardCharsets.UTF_8), 1 << 16);

            final State state = new State(writer);
            final long anchorNano = System.nanoTime();
            final long anchorWall = System.currentTimeMillis();
            final long anchorUptime = ManagementFactory.getRuntimeMXBean().getUptime();
            state.anchorNano = anchorNano;
            state.anchorWall = anchorWall;
            synchronized (LOCK) {
                writer.write("#v1 intervalMs=" + intervalMs + " seconds=" + seconds
                    + " anchorUptimeMs=" + anchorUptime + " anchorWallMs=" + anchorWall + "\n");
                writer.flush();
            }

            final Thread sampler = new Thread(() -> sample(state, seconds, intervalMs, anchorNano),
                "banditvault-sampler");
            sampler.setDaemon(true);
            // Lowest priority: it must never take a core away from class loading or the
            // render thread, both of which are what it is measuring.
            sampler.setPriority(Thread.MIN_PRIORITY);
            sampler.start();

            Runtime.getRuntime().addShutdownHook(new Thread(() -> stop(state), "banditvault-sampler-hook"));
            log("PROFILER_START file=" + file + " intervalMs=" + intervalMs + " seconds=" + seconds);
        } catch (Throwable t) {
            log("PROFILER_FAILED " + t);
        }
    }

    private static final class State {
        final BufferedWriter writer;
        final Map<String, Integer> stackIds = new HashMap<>();
        long anchorNano;
        long anchorWall;
        long deadlineNano;
        long overheadNanos;
        int ticks;
        long samples;
        int writeErrors;
        boolean closed;
        volatile boolean stopping;

        State(BufferedWriter writer) {
            this.writer = writer;
        }
    }

    private static void sample(State state, int seconds, int intervalMs, long startNano) {
        state.deadlineNano = startNano + (long) seconds * 1_000_000_000L;
        String reason = "deadline";
        try {
            while (!state.stopping) {
                final long before = System.nanoTime();
                if (before >= state.deadlineNano) {
                    break;
                }
                final Map<Thread, StackTraceElement[]> traces;
                try {
                    traces = Thread.getAllStackTraces();
                } catch (Throwable t) {
                    // A sampling failure is never fatal, it only loses one tick.
                    sleep(intervalMs);
                    continue;
                }
                final long after = System.nanoTime();
                state.overheadNanos += (after - before);
                final long wallMs = state.anchorWall + (before - state.anchorNano) / 1_000_000L;
                synchronized (LOCK) {
                    if (state.closed) {
                        return;
                    }
                    try {
                        writeTick(state, wallMs, traces);
                    } catch (IOException io) {
                        state.writeErrors++;
                        if (state.writeErrors > 20) {
                            reason = "write-error";
                            break;
                        }
                    }
                }
                state.ticks++;
                sleep(intervalMs);
            }
        } finally {
            finish(state, reason);
        }
    }

    private static void writeTick(State state, long wallMs, Map<Thread, StackTraceElement[]> traces)
        throws IOException {
        final BufferedWriter writer = state.writer;
        final Thread self = Thread.currentThread();
        for (Map.Entry<Thread, StackTraceElement[]> entry : traces.entrySet()) {
            final Thread thread = entry.getKey();
            if (thread == self || thread == null) {
                continue;
            }
            final String name = thread.getName();
            if (name == null || isSkipped(name)) {
                continue;
            }
            final StackTraceElement[] frames = entry.getValue();
            if (frames == null || frames.length == 0) {
                continue;
            }

            final String top = frames[0].toString();
            final String owner = ownerFrame(frames, top);
            final String key = top + " | " + owner;
            Integer id = state.stackIds.get(key);
            if (id == null) {
                id = state.stackIds.size();
                state.stackIds.put(key, id);
                writer.write("T " + id + " " + key + "\n");
            }
            writer.write("S " + wallMs + " " + stateCode(thread.getState()) + " " + id + " " + name + "\n");
            state.samples++;
        }
        // Two seconds of buffering: enough to keep the syscall count low, short enough
        // that a hard crash still leaves the tail of the profile on disk.
        if ((state.ticks & 15) == 0) {
            writer.flush();
        }
    }

    private static void stop(State state) {
        state.stopping = true;
        try {
            // Give the loop a chance to write its footer; it stops within one interval.
            for (int i = 0; i < 40 && !state.closed; i++) {
                Thread.sleep(25);
            }
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
        synchronized (LOCK) {
            if (!state.closed) {
                finish(state, "shutdown");
            }
        }
    }

    /** Writes the footer and closes the file. Caller holds {@link #LOCK} or is the sampler. */
    private static void finish(State state, String reason) {
        synchronized (LOCK) {
            if (state.closed) {
                return;
            }
            state.closed = true;
            try {
                state.writer.write("#end ticks=" + state.ticks + " samples=" + state.samples
                    + " overheadMs=" + (state.overheadNanos / 1_000_000L)
                    + " writeErrors=" + state.writeErrors + " reason=" + reason + "\n");
                state.writer.flush();
                state.writer.close();
            } catch (IOException ignored) {
                // nothing left to do, the file is a diagnostic
            }
            log("PROFILER_STOP ticks=" + state.ticks + " samples=" + state.samples
                + " overheadMs=" + (state.overheadNanos / 1_000_000L) + " reason=" + reason);
        }
    }

    private static boolean isSkipped(String name) {
        for (String prefix : SKIPPED_THREADS) {
            if (name.startsWith(prefix)) {
                return true;
            }
        }
        return false;
    }

    /**
     * The first frame that is not JDK plumbing: for a thread parked in
     * {@code Unsafe.park} that is the class that asked for the wait, which is the
     * frame the report actually needs.
     */
    private static String ownerFrame(StackTraceElement[] frames, String fallback) {
        for (StackTraceElement frame : frames) {
            final String className = frame.getClassName();
            if (!isInfrastructure(className)) {
                return frame.toString();
            }
        }
        return fallback;
    }

    private static boolean isInfrastructure(String className) {
        for (String prefix : INFRASTRUCTURE_PREFIXES) {
            if (className.startsWith(prefix)) {
                return true;
            }
        }
        return false;
    }

    private static char stateCode(Thread.State threadState) {
        switch (threadState) {
            case RUNNABLE:
                return 'R';
            case WAITING:
                return 'W';
            case TIMED_WAITING:
                return 'T';
            case BLOCKED:
                return 'B';
            case NEW:
                return 'N';
            default:
                return 'X';
        }
    }

    private static Path resolveFile() {
        String explicit = System.getProperty("banditvault.profile.file");
        if (explicit != null && !explicit.isEmpty()) {
            return Paths.get(explicit);
        }
        String dir = System.getProperty("banditvault.log.dir");
        if (dir == null || dir.isEmpty()) {
            dir = System.getProperty("user.dir");
        }
        if (dir == null || dir.isEmpty()) {
            return null;
        }
        return Paths.get(dir, "startup_profile.txt");
    }

    private static int intProperty(String key, int fallback) {
        try {
            final String raw = System.getProperty(key);
            if (raw == null || raw.trim().isEmpty()) {
                return fallback;
            }
            return Integer.parseInt(raw.trim());
        } catch (NumberFormatException nfe) {
            return fallback;
        }
    }

    private static void sleep(long millis) {
        try {
            Thread.sleep(millis);
        } catch (InterruptedException ie) {
            Thread.currentThread().interrupt();
        }
    }

    /** Startup lines go to stderr, which the launcher already redirects and tails. */
    private static void log(String message) {
        try {
            System.err.println(message);
            System.err.flush();
        } catch (Throwable ignored) {
            // stderr is closed during shutdown, nothing to report to
        }
    }
}
