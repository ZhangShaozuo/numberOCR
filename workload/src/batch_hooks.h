#pragma once
// Implemented by the HAP host. Standalone CLI builds need no host.
bool OcrCancelled();
void OcrReport(const char *format, ...);
int OcrMain(int argc, char **argv);
