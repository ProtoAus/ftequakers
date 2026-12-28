/*FTESurf Patch 3017: what the card was doing when it stopped. Included by vk_init.c.
  "Vulkan stopped working (vkQueueSubmit: ERROR_DEVICE_LOST)" names the call that noticed, not the work that failed: the card
  is a frame or more behind. Two extensions say more, each where the driver has it:
  - VK_AMD_buffer_marker (AMD, NVIDIA, Intel's Linux driver): between two passes the card writes a number to memory the
    processor can still read afterwards. One number says how far it had begun, the other how far it had finished.
  - VK_EXT_device_fault: the driver's own words, and the addresses it could not read or write.*/
#ifndef VK_AMD_BUFFER_MARKER_EXTENSION_NAME
#define VK_AMD_BUFFER_MARKER_EXTENSION_NAME "VK_AMD_buffer_marker"
#endif
typedef void (VKAPI_PTR *vkcm_write_t)(VkCommandBuffer cmd, VkPipelineStageFlagBits stage, VkBuffer buffer, VkDeviceSize offset, uint32_t marker);
static struct
{
	vkcm_write_t Write;
	VkBuffer buffer;
	VkDeviceMemory memory;
	volatile uint32_t *seen;	//[0]: the last pass begun, [1]: the last one finished
	uint32_t count;
	const char *name[256];		//of pass n, n & 255
#ifdef VK_EXT_device_fault
	PFN_vkGetDeviceFaultInfoEXT FaultInfo;
#endif
	int told;
	char what[192];				//for the report
} vkcm;

//what: a constant, it is read long after this. Main thread.
void VK_CardMark(VkCommandBuffer cmd, const char *what)
{
	uint32_t n;
	if (!vkcm.seen)
		return;
	n = ++vkcm.count;
	vkcm.name[n & 255] = what;
	vkcm.Write(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vkcm.buffer, sizeof(uint32_t), n - 1);
	vkcm.Write(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vkcm.buffer, 0, n);
}

static void VK_CardMark_Init(qboolean marker, qboolean fault)
{
	VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements need;
	void *map;
	memset(&vkcm, 0, sizeof(vkcm));
#ifdef VK_EXT_device_fault
	if (fault)
		vkcm.FaultInfo = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(vk.device, "vkGetDeviceFaultInfoEXT");
#endif
	vkcm.Write = marker ? (vkcm_write_t)vkGetDeviceProcAddr(vk.device, "vkCmdWriteBufferMarkerAMD") : NULL;
	if (!vkcm.Write)
		return;
	info.size = 2 * sizeof(uint32_t);
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(vk.device, &info, vkallocationcb, &vkcm.buffer) != VK_SUCCESS)
	{
		vkcm.buffer = VK_NULL_HANDLE;
		return;
	}
	vkGetBufferMemoryRequirements(vk.device, vkcm.buffer, &need);
	alloc.allocationSize = need.size;
	alloc.memoryTypeIndex = vk_find_memory_try(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
	if (alloc.memoryTypeIndex == ~0u)
		alloc.memoryTypeIndex = vk_find_memory_try(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (alloc.memoryTypeIndex == ~0u || vkAllocateMemory(vk.device, &alloc, vkallocationcb, &vkcm.memory) != VK_SUCCESS)
	{
		vkcm.memory = VK_NULL_HANDLE;
		return;
	}
	if (vkBindBufferMemory(vk.device, vkcm.buffer, vkcm.memory, 0) == VK_SUCCESS &&
		vkMapMemory(vk.device, vkcm.memory, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS)
	{
		memset(map, 0, info.size);
		vkcm.seen = map;
	}
}
//the device is idle or lost
static void VK_CardMark_Shutdown(void)
{
	if (vkcm.buffer)
		vkDestroyBuffer(vk.device, vkcm.buffer, vkallocationcb);
	if (vkcm.memory)
		vkFreeMemory(vk.device, vkcm.memory, vkallocationcb);	//unmaps it too
	memset(&vkcm, 0, sizeof(vkcm));
}

//the first thread that sees the loss. The card has to be lost: the driver's function may only be asked then.
static void VK_CardLost_Tell(void)
{
	if (vkcm.seen && vkcm.count)
	{
		const uint32_t begun = vkcm.seen[0], done = vkcm.seen[1];
		const char *b = begun && vkcm.count - begun < 256 ? vkcm.name[begun & 255] : "nothing";
		const char *d = done && vkcm.count - done < 256 ? vkcm.name[done & 255] : "nothing";
		Q_snprintfz(vkcm.what, sizeof(vkcm.what), "last begun %s, last finished %s", b, d);
		Con_Printf("The card had last begun: %s (%u). Last finished: %s (%u). Last asked for: %s (%u)\n", b, begun, d, done,
			vkcm.name[vkcm.count & 255], vkcm.count);
	}
#ifdef VK_EXT_device_fault
	if (vkcm.FaultInfo)
	{
		static const char *const kinds[] = {"nothing", "a bad read", "a bad write", "a bad instruction", "at unknown", "at invalid", "at the fault"};
		VkDeviceFaultCountsEXT counts = {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
		VkDeviceFaultInfoEXT info = {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
		VkDeviceFaultAddressInfoEXT addr[8];
		VkDeviceFaultVendorInfoEXT vendor[8];
		VkResult err = vkcm.FaultInfo(vk.device, &counts, NULL);
		uint32_t i;
		if (err != VK_SUCCESS && err != VK_INCOMPLETE)
			return;
		counts.addressInfoCount = min(counts.addressInfoCount, countof(addr));
		counts.vendorInfoCount = min(counts.vendorInfoCount, countof(vendor));
		counts.vendorBinarySize = 0;
		memset(addr, 0, sizeof(addr));
		memset(vendor, 0, sizeof(vendor));
		info.pAddressInfos = addr;
		info.pVendorInfos = vendor;
		err = vkcm.FaultInfo(vk.device, &counts, &info);
		if (err != VK_SUCCESS && err != VK_INCOMPLETE)
			return;
		Con_Printf("The driver says: %.255s\n", *info.description ? info.description : "nothing");
		if (*info.description)
			Q_snprintfz(vkcm.what + strlen(vkcm.what), sizeof(vkcm.what) - strlen(vkcm.what), "%s%.80s", *vkcm.what ? ", " : "", info.description);
		for (i = 0; i < counts.addressInfoCount; i++)
			Con_Printf(" %s, address %#"PRIx64" (to within %u bytes)\n", (unsigned int)addr[i].addressType < countof(kinds) ? kinds[addr[i].addressType] : "at",
				(uint64_t)addr[i].reportedAddress, (unsigned int)addr[i].addressPrecision);
		for (i = 0; i < counts.vendorInfoCount; i++)
			Con_Printf(" %.255s: code %#"PRIx64", data %#"PRIx64"\n", vendor[i].description, (uint64_t)vendor[i].vendorFaultCode, (uint64_t)vendor[i].vendorFaultData);
	}
#endif
}
