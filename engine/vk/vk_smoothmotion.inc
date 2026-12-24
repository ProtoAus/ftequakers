/*FTESurf Patch 2693: NVIDIA Smooth Motion on Linux. Included by vk_init.c.
  The driver can show an extra, generated frame between two of ours (RTX 40 and newer, Vulkan). It does so in its own Vulkan
  layer, VK_LAYER_NV_present, which the Vulkan loader switches on when NVPRESENT_ENABLE_SMOOTH_MOTION=1 is in the environment
  as the instance is created. vk_smooth_motion puts it there, so nobody needs a launch option; a change therefore waits for
  vid_restart, and vk_smooth_motion_status says so. A launch option the player set is left alone.
  Windows has this switch in the NVIDIA app instead, for each game.*/
#if defined(__linux__) && !defined(ANDROID)
#define VK_SMOOTHMOTION
#define SMOOTHMOTION_ENV "NVPRESENT_ENABLE_SMOOTH_MOTION"
#define SMOOTHMOTION_OURS "FTE_SMOOTH_MOTION"	//set beside it by us: a game we start (after an update) inherits both, and must not take it for a launch option
static struct
{
	qboolean asked;		//this instance was created with it on
	qboolean forced;	//by the player's own launch option, not by us
	qboolean layer;		//the driver brings the layer
	qboolean loaded;	//and the loader really took it
	qboolean gpu;		//RTX 40 or newer
	qboolean ready;		//a device was chosen: the fields above are known
} vksmooth;
static void VK_SmoothMotion_Changed(struct cvar_s *var, char *oldvalue);
static cvar_t vk_smooth_motion = CVARFCD("vk_smooth_motion", "0", CVAR_ARCHIVE, VK_SmoothMotion_Changed, "NVIDIA Smooth Motion (Vulkan renderer on Linux, RTX 40 and newer): the driver shows a generated frame between two real ones. Looks smoother, adds a little input lag. Applies after vid_restart.");
static cvar_t vk_smooth_motion_status = CVARFD("vk_smooth_motion_status", "", CVAR_NOSET|CVAR_NOSAVE, "What NVIDIA Smooth Motion is doing, or why it can't.");

static void VK_SmoothMotion_Changed(struct cvar_s *var, char *oldvalue)
{
	qboolean want = vk_smooth_motion.ival > 0;
	const char *s = "";
	if (!vksmooth.ready)
		return;
	if (!vksmooth.gpu)
		s = "Needs an RTX 40 series card or newer";
	else if (!vksmooth.layer)
		s = "Needs a newer NVIDIA driver";
	else if (vksmooth.forced)
		s = "On by launch option";
	else if (want != vksmooth.asked)
		s = want ? "Restart video to turn on" : "Restart video to turn off";
	else if (want)
		s = vksmooth.loaded ? "Loaded by the NVIDIA driver" : "The driver did not load it";
	if (strcmp(vk_smooth_motion_status.string, s))
		Cvar_ForceSet(&vk_smooth_motion_status, s);
}
static qboolean VK_SmoothMotion_Installed(void)
{
	PFN_vkEnumerateInstanceLayerProperties enumerate = (PFN_vkEnumerateInstanceLayerProperties)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
	VkLayerProperties *list;
	uint32_t count = 0, i;
	qboolean found = false;
	if (!enumerate || enumerate(&count, NULL) != VK_SUCCESS || !count)
		return false;
	list = Z_Malloc(sizeof(*list) * count);
	if (enumerate(&count, list) >= VK_SUCCESS)
		for (i = 0; i < count && !found; i++)
			found = !strcmp(list[i].layerName, "VK_LAYER_NV_present");
	Z_Free(list);
	return found;
}
//just before vkCreateInstance, where the loader reads the environment
static void VK_SmoothMotion_Request(void)
{
	const char *env = getenv(SMOOTHMOTION_ENV);
	qboolean ours = !!getenv(SMOOTHMOTION_OURS);
	vksmooth.ready = vksmooth.loaded = false;
	vksmooth.forced = env && !ours && !strcmp(env, "1");
	vksmooth.asked = vksmooth.forced || vk_smooth_motion.ival > 0;
	if (vksmooth.asked && !vksmooth.forced)
	{
		setenv(SMOOTHMOTION_ENV, "1", true);
		setenv(SMOOTHMOTION_OURS, "1", true);
	}
	else if (ours)
	{
		unsetenv(SMOOTHMOTION_ENV);
		unsetenv(SMOOTHMOTION_OURS);
	}
}
static void VK_SmoothMotion_Device(uint32_t vendor, uint32_t device)
{
	vksmooth.gpu = vendor == 0x10DE && device >= 0x2600;	//Ada is 0x26xx to 0x28xx, Blackwell comes after; Ampere ends at 0x25xx
	vksmooth.layer = VK_SmoothMotion_Installed();
	if (vksmooth.asked)
	{	//an implicit layer that fails to load is skipped without an error
		char line[1024];
		FILE *f = fopen("/proc/self/maps", "r");
		while (f && !vksmooth.loaded && fgets(line, sizeof(line), f))
			vksmooth.loaded = !!strstr(line, "libnvidia-present");
		if (f)
			fclose(f);
	}
	vksmooth.ready = true;
	VK_SmoothMotion_Changed(&vk_smooth_motion, NULL);
	if (vksmooth.asked)
		Con_DPrintf("Smooth Motion: %s (card %x:%x)\n", vk_smooth_motion_status.string, vendor, device);
}
#endif
