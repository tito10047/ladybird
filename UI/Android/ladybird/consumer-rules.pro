# The native code calls these by name, and finds the native methods by the names of their classes.
-keepclasseswithmembernames class sk.mostka.lienka.ladybird.** {
    native <methods>;
}
-keep class sk.mostka.lienka.ladybird.HelperLauncher {
    boolean launch(java.lang.String, long, java.lang.String[], java.lang.String[], java.lang.String[], int[], int[]);
    void terminate(long);
}
-keep class sk.mostka.lienka.ladybird.LadybirdTab {
    static void onNativeState(long, java.lang.String, java.lang.String, boolean, boolean, boolean, int, boolean);
    static void onNativeInputMethodState(long, boolean, boolean, int, int, int, java.lang.String, java.lang.String, boolean, boolean, long, long);
    static void onNativeSoftInputRequest(long);
    static void onNativePageScroll(long, float, float);
    static void onNativeFavicon(long, byte[], java.lang.String);
}
# Android starts the services by the names in the manifest.
-keep class * extends sk.mostka.lienka.ladybird.HelperService
