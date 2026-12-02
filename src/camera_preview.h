#pragma once

// Local, unauthenticated diagnostics for a trusted Wi-Fi network only.
void cameraPreviewBegin();

// Start just the key-protected stream; Edge uploads and motor control stay active.
void cameraStreamBegin(const char *deviceKey);
