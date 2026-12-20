package banditvault.diagnostics;

import java.io.File;
import java.io.IOException;
import java.lang.instrument.Instrumentation;
import java.nio.file.FileStore;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

public final class TempAccessProbeAgent {
    private TempAccessProbeAgent() {}

    public static void premain(String args, Instrumentation instrumentation) {
        log("AGENT_START version=2");
        probeDirectory("java.io.tmpdir", System.getProperty("java.io.tmpdir"));
        probeDirectory("jna.tmpdir", System.getProperty("jna.tmpdir"));
        probeDirectory("user.home", System.getProperty("user.home"));
        try {
            Class.forName("com.sun.jna.Native", false, ClassLoader.getSystemClassLoader());
            log("JNA_CLASS=AVAILABLE");
        } catch (Throwable t) {
            log("JNA_CLASS=UNAVAILABLE " + describe(t));
        }
        log("AGENT_END");
        // Installed last and in its own try block: the profiler is a diagnostic, the
        // temp-directory probes above are the reason this agent exists, and neither may
        // take the launch down with it.
        try {
            StartupProfiler.install();
        } catch (Throwable t) {
            log("PROFILER_INSTALL_FAILED " + describe(t));
        }
    }

    private static void probeDirectory(String label, String raw) {
        log("PROBE_BEGIN " + label + " path=" + raw);
        if (raw == null || raw.isEmpty()) {
            log("PROBE_SKIP " + label + " reason=empty");
            return;
        }
        Path path;
        try {
            path = Paths.get(raw);
            log("PATH exists=" + Files.exists(path)
                + " directory=" + Files.isDirectory(path)
                + " writable=" + Files.isWritable(path)
                + " readable=" + Files.isReadable(path));
        } catch (Throwable t) {
            log("PATH_CHECK_FAILED " + describe(t));
            return;
        }
        try {
            FileStore store = Files.getFileStore(path);
            log("FILE_STORE_OK name=" + store.name() + " type=" + store.type()
                + " usable=" + store.getUsableSpace());
        } catch (Throwable t) {
            log("FILE_STORE_FAILED " + describe(t));
        }
        try {
            Path temp = Files.createTempFile(path, "javauwp-probe-", ".tmp");
            try {
                Files.write(temp, new byte[] { 0x42 });
                log("NIO_CREATE_WRITE_OK file=" + temp.getFileName());
            } finally {
                Files.deleteIfExists(temp);
            }
        } catch (Throwable t) {
            log("NIO_CREATE_WRITE_FAILED " + describe(t));
        }
        try {
            File temp = File.createTempFile("javauwp-probe-", ".tmp", path.toFile());
            try {
                boolean canWrite = temp.canWrite();
                log("FILE_CREATE_OK canWrite=" + canWrite + " name=" + temp.getName());
            } finally {
                if (!temp.delete()) log("FILE_DELETE_FAILED name=" + temp.getName());
            }
        } catch (Throwable t) {
            log("FILE_CREATE_FAILED " + describe(t));
        }
        try {
            log("FILE_CAN_WRITE=" + path.toFile().canWrite());
        } catch (Throwable t) {
            log("FILE_CAN_WRITE_FAILED " + describe(t));
        }
        log("PROBE_END " + label);
    }

    private static String describe(Throwable t) {
        return t.getClass().getName() + ": " + String.valueOf(t.getMessage());
    }

    private static void log(String message) {
        System.err.println("[JavaUWP-TempProbe] " + message);
        System.err.flush();
    }
}
