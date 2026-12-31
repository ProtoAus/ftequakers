/*FTESurf Patch 3012: HDR monitors. vk_hdr 1 opens the window in HDR10 (10 bits a colour, the PQ curve, BT.2020's primaries)
  where the desktop offers it. The whole frame is drawn as before into a half-float picture that stands in for the window
  (vk.window, as the film's does), full white at 1, and VK_HDR_FrameEnd's one pass turns that into light: white is
  vk_hdr_white nits, and what the scene holds above it, which a normal window cuts off, goes on up to vk_hdr_peak.
  So everything up to white looks as it does without HDR, screenshots and films included (they are cut at white).
  vk.backbufformat stays what a normal window would get: no shader is made again for the switch.*/
static struct
{
	qboolean on;		//the window is HDR10
	qboolean refused;	//the driver offered it and then would not make it: not again until vk_hdr is set
	struct vk_rendertarg rt;
	PFN_vkSetHdrMetadataEXT SetHdrMetadata;
} vkhdr;

static float VK_HDR_White(void)
{
	return bound(80, vk_hdr_white.value, 1000);
}
static float VK_HDR_Peak(void)
{
	return bound(VK_HDR_White(), vk_hdr_peak.value, 10000);
}
/*VK_CreateSwapChain: is the window to be HDR10? Whatever the answer, the list keeps only the formats of the normal colour
  space, if it has any: it was all of them before the instance extension, and the choices below are made from those.*/
static qboolean VK_HDR_Choose(VkSurfaceFormatKHR *fmts, uint32_t *count)
{
	const char *status;
	qboolean offered = false, on;
	uint32_t i, plain = 0;
	for (i = 0; i < *count; i++)
	{
		if (fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
			offered = true;
		if (fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			fmts[plain++] = fmts[i];
	}
	if (plain)
		*count = plain;
	if (vk_hdr.modified)
		vkhdr.refused = false;
	vk_hdr.modified = false;
	on = vk_hdr.ival > 0 && offered && !vkhdr.refused && !vid.vr && !vid_srgb.ival && !(vid.flags & (VID_SRGBAWARE|VID_FP16));
	if (on)
		status = "On";
	else if (!offered)
		status = "Your desktop offers no HDR";
	else if (vkhdr.refused)
		status = "The driver refused HDR";
	else
		status = vk_hdr.ival > 0 ? "Not with vid_srgb" : "Off";
	if (strcmp(vk_hdr_status.string, status))
	{
		Cvar_ForceSet(&vk_hdr_status, status);
		if (on)
			Con_Printf("HDR: on, white %g nits, brightest %g nits\n", VK_HDR_White(), VK_HDR_Peak());
		else if (vk_hdr.ival > 0)
			Con_Printf("HDR: off. %s\n", status);
	}
	return on;
}
//What the picture holds, for the monitor's own tone mapping. The swapchain is new, or a slider moved.
static void VK_HDR_Tell(void)
{
	VkHdrMetadataEXT md = {VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
	vk_hdr_white.modified = vk_hdr_peak.modified = false;
	if (!vkhdr.on || !vk.swapchain || !vkhdr.SetHdrMetadata)
		return;
	md.displayPrimaryRed = (VkXYColorEXT){0.708, 0.292};	//BT.2020
	md.displayPrimaryGreen = (VkXYColorEXT){0.170, 0.797};
	md.displayPrimaryBlue = (VkXYColorEXT){0.131, 0.046};
	md.whitePoint = (VkXYColorEXT){0.3127, 0.3290};
	md.maxLuminance = md.maxContentLightLevel = VK_HDR_Peak();
	md.minLuminance = 0.001;
	md.maxFrameAverageLightLevel = VK_HDR_White();
	vkhdr.SetHdrMetadata(vk.device, 1, &vk.swapchain, &md);
}
//What the frame is drawn on: the window, or its stand-in.
static struct vk_rendertarg *VK_HDR_Window(void)
{
	return vkhdr.on && vkhdr.rt.framebuffer ? &vkhdr.rt : vk.frame->backbuf;
}
static void VK_HDR_FrameBegin(void)
{
	if (!vkhdr.on || vk.rendertarg != vk.window)
		return;
	if (vk_hdr_white.modified || vk_hdr_peak.modified)
		VK_HDR_Tell();
	vkhdr.rt.rpassflags = RP_FP16;
	vkhdr.rt.name = "the HDR picture";
	VKBE_RT_Gen(&vkhdr.rt, NULL, vk.window->width, vk.window->height, true, RT_IMAGEFLAGS);
	VKBE_RT_Begin(&vkhdr.rt);
	vk.window = &vkhdr.rt;
	VK_Set2D();
}
static void VK_LateWarp_TargetEnd(struct vk_rendertarg *targ);
static void VK_HDR_FrameEnd(void)
{
	shader_t *shader;
	if (!vkhdr.on || vk.window != &vkhdr.rt)
		return;
	VK_LateWarp_TargetEnd(&vkhdr.rt);
	vk.window = vk.frame->backbuf;
	VK_Set2D();
	shader = R_RegisterShader("fte_hdrout", SUF_NONE,
		"{\n"
			"program ftesurf_hdrout\n"
			"affine\n"
			"{\n"
				"map $sourcecolour\n"
				"nodepthtest\n"
			"}\n"
		"}\n");
	vk.sourcecolour = &vkhdr.rt.q_colour;
	R2D_ImageColours(VK_HDR_White(), VK_HDR_Peak(), 0, 1);
	R2D_Image(0, 0, vid.width, vid.height, 0, 0, 1, 1, shader);
	R2D_ImageColours(1, 1, 1, 1);
	if (R2D_Flush)
		R2D_Flush();
	VKBE_RenderToTextureUpdate2d(false);	//$sourcecolour back
}
static void VK_HDR_Shutdown(void)
{	//the device is idle
	VKBE_RT_Gen(&vkhdr.rt, NULL, 0, 0, false, RT_IMAGEFLAGS);
	vkhdr.on = vkhdr.refused = false;
	vkhdr.SetHdrMetadata = NULL;
}
//The exposure meter reads bytes: a half-float picture's pixels as the 8-bit window would have held them.
static qbyte VK_HDR_Byte(unsigned short half)
{
	const int e = (half >> 10) & 31;
	const float v = (half & 0x8000) || !e ? 0 : ldexp(1024 + (half & 1023), e - 25);
	return (v >= 1) ? 255 : (qbyte)(v * 255 + 0.5f);	//(and an infinity)
}
