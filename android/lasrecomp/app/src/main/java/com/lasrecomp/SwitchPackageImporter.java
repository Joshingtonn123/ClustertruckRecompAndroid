package com.lasrecomp;

/** Built-in NSP/XCI importer, backed by the pinned Peanuts Native libnximport library. */
public final class SwitchPackageImporter {
    static {
        System.loadLibrary("clustertruck_import");
    }

    private SwitchPackageImporter() {}

    public interface Progress {
        void on(String step, long done, long total);
    }

    /** Load the user's private prod.keys file. Returns 0 on success. */
    public static native int loadKeys(String prodKeysPath);

    /** Estimated unpacked bytes for the selected base title and its updates/DLC. Negative on error. */
    public static native long estimateBytes(String[] inputPaths);

    /** Import selected NSP/XCI files into an output directory containing exefs/ and romfs/. */
    public static native int importPackages(String[] inputPaths, String outputDirectory, Progress progress);

    /** Last error from the importer, or an explanatory wrapper error. */
    public static native String lastError();
}
