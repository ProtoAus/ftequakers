// Linux DRM query for the Wayland HUD. No DRM master, lease, or modeset requests.
#ifndef FTE_GL_WAYLANDVRR_H
#define FTE_GL_WAYLANDVRR_H

#if defined(__linux__) && defined(__has_include)
#if __has_include(<libdrm/drm.h>)
#define WL_DRM_VRR
#include <libdrm/drm.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

// True means this device has the named connector, even if we cannot read VRR.
static qboolean WL_DrmConnectorVRR(int fd, const char *name, int width, int height, pipelinevrr_t *vrr)
{
	struct stat st;
	struct drm_mode_modeinfo mode;
	struct drm_mode_get_connector connector = {0};
	struct drm_mode_get_encoder encoder = {0};
	struct drm_mode_crtc crtc = {0};
	struct drm_mode_obj_get_properties props = {0};
	uint32_t ids[64];
	uint64_t values[64];
	char link[512], path[96], *card;
	const char *p;
	FILE *file;
	unsigned int id, i;
	ssize_t len;

	for (p = name; (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		(*p >= '0' && *p <= '9') || *p == '-'; p++)
		;
	if (*p || p == name || p - name >= 32 || fstat(fd, &st) || !S_ISCHR(st.st_mode))
		return false;
	Q_snprintfz(path, sizeof(path), "/sys/dev/char/%u:%u", major(st.st_rdev), minor(st.st_rdev));
	len = readlink(path, link, sizeof(link) - 1);
	if (len <= 0 || (size_t)len >= sizeof(link) - 1)
		return false;
	link[len] = 0;
	card = strrchr(link, '/');
	if (!card || strncmp(++card, "card", 4) || !card[4] || strlen(card) > 14 || card[4 + strspn(card + 4, "0123456789")])
		return false;
	Q_snprintfz(path, sizeof(path), "/sys/class/drm/%s-%s/connector_id", card, name);
	file = fopen(path, "r");
	if (!file)
		return false;
	i = fscanf(file, "%u", &id);
	fclose(file);
	if (i != 1 || !id)
		return false;

	*vrr = PIPELINE_VRR_UNKNOWN;
	connector.connector_id = id;
	connector.count_modes = 1; // Zero could force-probe the hardware instead of reading cached state.
	connector.modes_ptr = (uintptr_t)&mode;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) || !connector.encoder_id)
		return true;
	encoder.encoder_id = connector.encoder_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) || !encoder.crtc_id)
		return true;
	// wl_output.name needn't be a kernel connector name. Also require the live mode to match.
	crtc.crtc_id = encoder.crtc_id;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) || !crtc.mode_valid || crtc.mode.hdisplay != width || crtc.mode.vdisplay != height)
		return true;
	props.obj_id = crtc.crtc_id;
	props.obj_type = DRM_MODE_OBJECT_CRTC;
	props.count_props = countof(ids);
	props.props_ptr = (uintptr_t)ids;
	props.prop_values_ptr = (uintptr_t)values;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) || props.count_props > countof(ids))
		return true;
	for (i = 0; i < props.count_props; i++)
	{
		struct drm_mode_get_property prop = {0};
		prop.prop_id = ids[i];
		if (!ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) && !strncmp(prop.name, "VRR_ENABLED", sizeof(prop.name)))
		{
			if (values[i] == 0 || values[i] == 1)
				*vrr = values[i] ? PIPELINE_VRR_ENABLED : PIPELINE_VRR_DISABLED;
			break;
		}
	}
	return true;
}
#endif
#endif
#endif
