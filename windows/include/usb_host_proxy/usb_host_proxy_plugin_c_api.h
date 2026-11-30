#ifndef FLUTTER_PLUGIN_USB_HOST_PROXY_PLUGIN_C_API_H_
#define FLUTTER_PLUGIN_USB_HOST_PROXY_PLUGIN_C_API_H_

#include <flutter_plugin_registrar.h>

#ifdef USB_HOST_PROXY_PLUGIN_IMPL
#define USB_HOST_PROXY_EXPORT __declspec(dllexport)
#else
#define USB_HOST_PROXY_EXPORT __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

USB_HOST_PROXY_EXPORT void UsbHostProxyPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar);

#ifdef __cplusplus
}
#endif

#endif  // FLUTTER_PLUGIN_USB_HOST_PROXY_PLUGIN_C_API_H_
