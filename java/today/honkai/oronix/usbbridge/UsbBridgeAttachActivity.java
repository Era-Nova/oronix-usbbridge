package today.honkai.oronix.usbbridge;

import android.app.Activity;
import android.content.Intent;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;

/**
 * Minimal translucent {@code noHistory} trampoline Activity handling opt-in
 * {@link UsbManager#ACTION_USB_DEVICE_ATTACHED} events.
 *
 * Disabled by default in {@code AndroidManifest.xml} ({@code android:enabled="false"})
 * and only enabled when the user explicitly toggles it in {@link UsbBridgeSetupActivity}.
 */
public final class UsbBridgeAttachActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        UsbBridgeHub hub = UsbBridgeHub.getInstance();
        hub.init(this);
        Intent intent = getIntent();
        if (intent != null && UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(intent.getAction())) {
            UsbDevice dev = UsbBridgeHub.extractUsbDeviceExtra(intent);
            hub.onUsbDeviceAttached(this, dev, true);
        }
        finish();
        disableCloseTransition();
    }

    private void disableCloseTransition() {
        if (Build.VERSION.SDK_INT >= 34) {
            overrideActivityTransition(OVERRIDE_TRANSITION_CLOSE, 0, 0);
        } else {
            disableCloseTransitionLegacy();
        }
    }

    @SuppressWarnings("deprecation")
    private void disableCloseTransitionLegacy() {
        overridePendingTransition(0, 0);
    }
}
