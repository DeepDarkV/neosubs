/**
 * Runtime-visible subclass of the app's abstract default-package `ty2`
 * (Kotlin ContinuationImpl). The app's R8 output keeps these classes in the
 * default package, so this helper must live there too. Compiled against the
 * stubs next to it and loaded with parent = app classloader, so the superclass
 * resolves to the real app class.
 */
public final class etaTy2Box extends ty2 {
    public etaTy2Box(ry2 completion) {
        super(completion);
    }
}
