package com.eta.neosubs;

/**
 * Loaded in its own DexClassLoader (see Module#ensureHelper) whose linker
 * namespace search path includes NeoPlayer's native library directory, so
 * libneosubext.so can resolve libffmpeg.so from the app.
 */
public final class NativeExtract {
    public static native int extractSubtitle(String path, String headers, int streamIndex,
            String lang, String title, String codecHint, String outPath);

    /** Human readable status / refusal reason of the last extraction. */
    public static native String lastStatus();

    public static void load(String soPath) {
        System.load(soPath);
    }
}
