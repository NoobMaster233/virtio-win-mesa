This directory has a Gallium state tracker for D3D10 UMD DDI.

It still uses TGSI, not not NIR.

Currently it only supports SW rasterizers.  See
src/gallium/targets/d3d10umd/README.md for further details.

### Experimental NV12 Texture2D path

Set `D3D10UMD_YTTRIUM_NV12=1` before starting a test process. This opt-in
path represents a local, even-sized D3D11 NV12 texture as two Gallium
resources. Create an R8_UNORM SRV for Y and an R8G8_UNORM SRV for UV.
Initial data and staging maps use one byte pitch for both planes, with
interleaved UV immediately after all Y rows. Use even coordinates and
extents for region transfers.

Only single-sample, single-mip, non-array Texture2D resources with shader
resource binding or no binding are handled. Shared handles, primary
surfaces, decoder bindings, P010 and video device callbacks are outside
this experiment. Leave the variable unset for the existing path.

### H.264 D3D11VA lab branch

This fork adds a separate opt-in video DDI experiment on top of the
single-texture NV12 changes. It depends on a companion VA-API worker in
a private network namespace. See the [lab setup and validation code](https://github.com/NoobMaster233/n6000-gpu-share/tree/main/windows/d3d11va)
before use. No global enablement is intended.

In a disposable x64 Windows guest, set both
`D3D10UMD_YTTRIUM_NV12=1` and `D3D10UMD_YTTRIUM_AVC=1` in the test
process. `N6_AVC_TRACE=1` adds diagnostic output to stderr. The transport
only uses a dedicated TAP with the sample MAC and link-local addresses.
The link carries cleartext video and is for a trusted guest only.

The supported path is H.264 VLD, unprotected 8-bit progressive 4:2:0,
one short-slice submission per frame, up to 1920x1088 coded pixels,
and an NV12 decoder-output array of up to 32 slices. The host holds
the reference surfaces. Completed NV12 frames are transferred into the
guest's two-plane texture array. This is a synchronous prototype with
no video processor or encode DDI. The host-specific transport and video
code are deliberately kept off the upstream NV12 review branch.
