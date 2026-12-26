# R8 shrinking & obfuscation rules for Oronix UsbBridge companion APK.
# Manifest components (UsbBridgeSetupActivity, UsbBridgeIpcService,
# UsbBridgeAttachActivity) are kept automatically via aapt2-generated aapt-rules.pro.

-allowaccessmodification
-repackageclasses ''
-keepattributes SourceFile,LineNumberTable
-renamesourcefileattribute UsbBridge
