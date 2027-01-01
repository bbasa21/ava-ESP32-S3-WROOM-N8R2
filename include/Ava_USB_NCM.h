#ifndef AVA_USB_NCM_H
#define AVA_USB_NCM_H

// USB NCM tethering service.
// The native USB NCM interface remains available when Wi-Fi is disconnected.
bool avaNcmBegin();
void avaNcmUpdate();

#endif
