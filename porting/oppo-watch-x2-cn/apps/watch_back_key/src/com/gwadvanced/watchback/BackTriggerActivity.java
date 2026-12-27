package com.gwadvanced.watchback;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/**
 * Zero-UI transparent launcher entry point meant to be bound to the watch lower
 * hardware key (F2). Finishes immediately with zero transition animation so focus
 * returns to the underlying foreground app before BACK is injected.
 */
public final class BackTriggerActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        BackDispatcher.triggerBack(getApplicationContext());
        finish();
        overridePendingTransition(0, 0);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        BackDispatcher.triggerBack(getApplicationContext());
        finish();
        overridePendingTransition(0, 0);
    }
}
