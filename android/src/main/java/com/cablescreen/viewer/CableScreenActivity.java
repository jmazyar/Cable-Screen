package com.cablescreen.viewer;

import android.app.NativeActivity;
import android.os.Bundle;
import android.view.WindowManager;
import java.lang.ref.WeakReference;

public final class CableScreenActivity extends NativeActivity {
    private static volatile WeakReference<CableScreenActivity> current =
        new WeakReference<>(null);

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        current = new WeakReference<>(this);
    }

    @Override
    protected void onDestroy() {
        if (current.get() == this) {
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            current = new WeakReference<>(null);
        }
        super.onDestroy();
    }

    public static boolean setKeepScreenOn(boolean enabled) {
        CableScreenActivity activity = current.get();
        if (activity == null) {
            return false;
        }
        activity.runOnUiThread(() -> {
            if (current.get() != activity) {
                return;
            }
            if (enabled) {
                activity.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            } else {
                activity.getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            }
        });
        return true;
    }
}
