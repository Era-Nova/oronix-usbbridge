package today.honkai.oronix.usbbridge;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;
import today.honkai.oronix.usb.UsbBridgeLogic;
import today.honkai.oronix.usb.UsbBridgeProtocol;
import today.honkai.oronix.usb.UsbBridgeVerifier;

/**
 * Bound Binder IPC service exposed by the standalone UsbBridge companion APK
 * exclusively to the signature-verified {@code today.honkai.oronix} main application.
 */
public final class UsbBridgeIpcService extends Service {
    private final UsbBridgeProtocol.ServiceStub stub = new UsbBridgeProtocol.ServiceStub() {
        @Override
        protected boolean isCallerAuthorized(int callingUid) {
            if (UsbBridgeHub.getInstance().isActiveSessionUid(callingUid)) {
                return true;
            }
            return UsbBridgeVerifier.verifyPeer(
                UsbBridgeIpcService.this, callingUid, UsbBridgeLogic.HOST_PACKAGE);
        }

        @Override
        protected int onGetStatus() {
            return UsbBridgeHub.getInstance().getStatusFlags();
        }

        @Override
        protected UsbBridgeProtocol.RegisterReply onRegisterSession(
                int callingUid, int clientProtocolVersion, IBinder callbackBinder) {
            return UsbBridgeHub.getInstance().registerSession(
                callingUid, clientProtocolVersion, callbackBinder);
        }

        @Override
        protected void onUnregisterSession(int callingUid, int sessionToken) {
            UsbBridgeHub.getInstance().unregisterSession(callingUid, sessionToken);
        }

        @Override
        protected UsbBridgeProtocol.ListDevicesReply onListDevices(
                int callingUid, int sessionToken) {
            return UsbBridgeHub.getInstance().listDevicesIpc(
                UsbBridgeIpcService.this, callingUid, sessionToken);
        }

        @Override
        protected int onRequestPermission(
                int callingUid, int sessionToken, int busNum, int devNum) {
            return UsbBridgeHub.getInstance().requestPermissionIpc(
                UsbBridgeIpcService.this, callingUid, sessionToken, busNum, devNum);
        }

        @Override
        protected UsbBridgeProtocol.OpenDeviceReply onOpenDevice(
                int callingUid, int sessionToken, int busNum, int devNum, int openFlags) {
            return UsbBridgeHub.getInstance().openDeviceIpc(
                UsbBridgeIpcService.this, callingUid, sessionToken, busNum, devNum, openFlags);
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        UsbBridgeHub.getInstance().init(this);
    }

    @Override
    public IBinder onBind(Intent intent) {
        return stub;
    }

    @Override
    public boolean onUnbind(Intent intent) {
        UsbBridgeHub.getInstance().clearSessionOnUnbind();
        return super.onUnbind(intent);
    }

    @Override
    public void onDestroy() {
        UsbBridgeHub.getInstance().clearSessionOnUnbind();
        super.onDestroy();
    }
}
