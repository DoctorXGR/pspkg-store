# Link-only import stubs for the PS5 WebBrowserDialog common dialog API.
# The PS5 native loader resolves these public API imports at runtime.
# Adapted from Orbit Store's app/tooling/native/stubs (GPL-3.0-or-later).
.text
.global sceWebBrowserDialogInitialize
.type sceWebBrowserDialogInitialize, @function
sceWebBrowserDialogInitialize:
  ret
.size sceWebBrowserDialogInitialize, .-sceWebBrowserDialogInitialize
.global sceWebBrowserDialogOpen
.type sceWebBrowserDialogOpen, @function
sceWebBrowserDialogOpen:
  ret
.size sceWebBrowserDialogOpen, .-sceWebBrowserDialogOpen
.global sceWebBrowserDialogUpdateStatus
.type sceWebBrowserDialogUpdateStatus, @function
sceWebBrowserDialogUpdateStatus:
  ret
.size sceWebBrowserDialogUpdateStatus, .-sceWebBrowserDialogUpdateStatus
.global sceWebBrowserDialogGetResult
.type sceWebBrowserDialogGetResult, @function
sceWebBrowserDialogGetResult:
  ret
.size sceWebBrowserDialogGetResult, .-sceWebBrowserDialogGetResult
.global sceWebBrowserDialogClose
.type sceWebBrowserDialogClose, @function
sceWebBrowserDialogClose:
  ret
.size sceWebBrowserDialogClose, .-sceWebBrowserDialogClose
