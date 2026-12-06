// GeneralsX @feature Vulkan 04/12/2026 The XR host's side of the Vulkan
// backend (gxvk_host.h): the device made early, and the host's own drawing
// into the images an OpenXR runtime hands out. Part of vk_pipeline.cpp's
// translation unit (included at its end), like that file is of d3d8gles.cpp.
//
// The host draws a handful of things a frame - quads, panels, hands - so
// nothing here is built for throughput: each eye is one pass, submitted and
// waited for, like everything else during bring-up.

static uint64_t gxvkHandleKey(VkImage image) { return (uint64_t)image; }

bool GXVkPipeline::createDeviceNow(const GXVkDeviceHooks *hooks, GXVkDeviceInfo *info)
{
	if (!m_deviceReady) {
		if (m_instance != VK_NULL_HANDLE) return false; // tried before, and failed
		m_hooks = hooks ? *hooks : GXVkDeviceHooks{};
		const bool ok = createInstance() && pickPhysicalDevice() && createDevice();
		gxvkLog("device made ahead of the game: %s", ok ? "ready" : "FAILED");
		if (!ok) return false;
	}
	if (info) {
		info->instance = m_instance;
		info->physicalDevice = m_physical;
		info->device = m_device;
		info->queueFamily = m_queueFamily;
		info->queueIndex = 0;
	}
	return true;
}

bool GXVkPipeline::createHostResources()
{
	if (m_hostLayout != VK_NULL_HANDLE) return true;
	if (!m_deviceReady || m_hostFailed) return false;
	m_hostFailed = true; // until everything below exists

	VkDescriptorSetLayoutBinding texture{};
	texture.binding = 0;
	texture.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	texture.descriptorCount = 1;
	texture.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	set.bindingCount = 1;
	set.pBindings = &texture;
	if (!gxvkOk(vkCreateDescriptorSetLayout(m_device, &set, nullptr, &m_hostSetLayout), "host set layout")) return false;

	const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
	VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	layout.setLayoutCount = 1;
	layout.pSetLayouts = &m_hostSetLayout;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges = &push;
	VkPipelineLayout made = VK_NULL_HANDLE;
	if (!gxvkOk(vkCreatePipelineLayout(m_device, &layout, nullptr, &made), "host pipeline layout")) return false;

	VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	sampler.minFilter = sampler.magFilter = VK_FILTER_LINEAR;
	sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sampler.maxLod = 0.25f; // base level only
	if (!gxvkOk(vkCreateSampler(m_device, &sampler, nullptr, &m_hostLinear), "host sampler")) return false;
	sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	sampler.maxLod = VK_LOD_CLAMP_NONE;
	sampler.anisotropyEnable = m_anisotropy > 1.0f ? VK_TRUE : VK_FALSE;
	sampler.maxAnisotropy = m_anisotropy;
	if (!gxvkOk(vkCreateSampler(m_device, &sampler, nullptr, &m_hostTrilinear), "host mipmap sampler")) return false;

	m_hostLayout = made;
	m_hostFailed = false;
	return true;
}

unsigned GXVkPipeline::hostProgram(const char *vertex, const char *fragment, const int *attributeFloats, int attributeCount)
{
	if (!vertex || !fragment || !attributeFloats || attributeCount < 1 || attributeCount > 4) return 0;
	if (!createHostResources()) return 0;
	HostProgram program;
	for (int i = 0; i < attributeCount; i++) {
		const int floats = attributeFloats[i];
		if (floats < 1 || floats > 4) return 0;
		static const VkFormat formats[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT,
		                                   VK_FORMAT_R32G32B32A32_SFLOAT};
		program.attributes[i].location = (uint32_t)i;
		program.attributes[i].binding = 0;
		program.attributes[i].format = formats[floats - 1];
		program.attributes[i].offset = program.stride;
		program.stride += (uint32_t)floats * sizeof(float);
	}
	program.attributeCount = (uint32_t)attributeCount;
	std::vector<uint32_t> vertexSpirv, fragmentSpirv;
	if (!gxvkCompileGLSL(false, vertex, vertexSpirv) || !gxvkCompileGLSL(true, fragment, fragmentSpirv)) return 0;
	// What a draw must bind, read off the compiled shader: a draw that would
	// leave its texture unbound is dropped rather than left to the driver.
	// (OpTypeImage is instruction 25; its fifth operand says "arrayed".)
	for (size_t at = 5; at < fragmentSpirv.size();) {
		const uint32_t opcode = fragmentSpirv[at] & 0xFFFFu, words = fragmentSpirv[at] >> 16;
		if (words == 0) break;
		if (opcode == 25 && words >= 6 && at + 5 < fragmentSpirv.size())
			(fragmentSpirv[at + 5] ? program.samplerArray : program.sampler2D) = true;
		at += words;
	}
	VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	info.codeSize = vertexSpirv.size() * 4;
	info.pCode = vertexSpirv.data();
	bool ok = gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &program.vs), "vkCreateShaderModule(host vertex)");
	info.codeSize = fragmentSpirv.size() * 4;
	info.pCode = fragmentSpirv.data();
	ok = ok && gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &program.fs), "vkCreateShaderModule(host fragment)");
	if (!ok) {
		if (program.vs) vkDestroyShaderModule(m_device, program.vs, nullptr);
		return 0;
	}
	std::lock_guard<std::mutex> hold(m_hostProgramLock);
	m_hostPrograms.push_back(program);
	return (unsigned)m_hostPrograms.size();
}

unsigned GXVkPipeline::hostTexture(unsigned name, int width, int height, const unsigned char *rgba, bool mipmaps)
{
	if (!m_deviceReady || !rgba || width <= 0 || height <= 0 || width > 8192 || height > 8192) return 0;
	uint32_t levels = 1;
	if (mipmaps) {
		for (int size = width > height ? width : height; size > 1; size >>= 1) levels++;
	}
	GXVkTexture *texture = nullptr;
	if (name) {
		const auto found = m_hostTextures.find(name);
		if (found == m_hostTextures.end()) return 0;
		texture = found->second;
		// Display mode: one a publication names is never filled again in place.
		if (texture->image.width != (uint32_t)width || texture->image.height != (uint32_t)height ||
		    texture->image.levels != levels || texture->displayRefs > 0) {
			retireHostTexture(texture); // commands already recorded may still sample it
			texture = nullptr;
		}
	} else {
		name = m_hostTextureNext++;
	}
	if (!texture) {
		texture = new GXVkTexture();
		if (!createImage(texture->image, (uint32_t)width, (uint32_t)height, VK_FORMAT_R8G8B8A8_UNORM,
		                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, levels)) {
			destroyTexture(*texture);
			delete texture;
			m_hostTextures.erase(name);
			return 0;
		}
		m_hostTextures[name] = texture;
	}
	// A texture that could not be filled is not handed out as one: the caller
	// gets 0, as for one that could not be made, and makes it again later.
	const auto giveUp = [&]() -> unsigned {
		retireHostTexture(texture); // commands already recorded may still sample it
		m_hostTextures.erase(name);
		return 0;
	};
	m_hostRecording = true;
	const bool uploading = beginUpload();
	m_hostRecording = false;
	if (!uploading) return giveUp();

	transition(m_uploadCmd, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	bool whole = true;
	// Smaller levels are each the average of the one above, two by two: what
	// glGenerateMipmap gives the OpenGL ES host.
	std::vector<uint8_t> previous, current;
	uint32_t w = (uint32_t)width, h = (uint32_t)height;
	for (uint32_t level = 0; level < levels; level++) {
		const uint8_t *texels = rgba;
		if (level > 0) {
			const uint32_t pw = w, ph = h;
			const uint8_t *from = level == 1 ? rgba : previous.data();
			w = pw > 1 ? pw / 2 : 1;
			h = ph > 1 ? ph / 2 : 1;
			current.resize((size_t)w * h * 4);
			for (uint32_t y = 0; y < h; y++) {
				const uint32_t y0 = y * 2 < ph ? y * 2 : ph - 1, y1 = y0 + 1 < ph ? y0 + 1 : y0;
				for (uint32_t x = 0; x < w; x++) {
					const uint32_t x0 = x * 2 < pw ? x * 2 : pw - 1, x1 = x0 + 1 < pw ? x0 + 1 : x0;
					for (uint32_t c = 0; c < 4; c++) {
						const unsigned sum = from[((size_t)y0 * pw + x0) * 4 + c] + from[((size_t)y0 * pw + x1) * 4 + c] +
						                     from[((size_t)y1 * pw + x0) * 4 + c] + from[((size_t)y1 * pw + x1) * 4 + c];
						current[((size_t)y * w + x) * 4 + c] = (uint8_t)((sum + 2) / 4);
					}
				}
			}
			previous.swap(current);
			texels = previous.data();
		}
		const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceSize offset = 0;
		uint8_t *staging = stagingAlloc(bytes, &buffer, &offset);
		if (!staging) {
			whole = false;
			break;
		}
		memcpy(staging, texels, (size_t)bytes);
		VkBufferImageCopy region{};
		region.bufferOffset = offset;
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
		region.imageExtent = {w, h, 1};
		vkCmdCopyBufferToImage(m_uploadCmd, buffer, texture->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}
	transition(m_uploadCmd, texture->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	return whole ? name : giveUp();
}

void GXVkPipeline::hostDeleteTexture(unsigned name)
{
	const auto found = m_hostTextures.find(name);
	if (found == m_hostTextures.end()) return;
	retireHostTexture(found->second);
	m_hostTextures.erase(found);
}

unsigned GXVkPipeline::hostMesh(unsigned name, const void *vertices, int vertexBytes, const uint32_t *indices, int indexCount)
{
	if (!m_deviceReady || !vertices || vertexBytes <= 0 || indexCount < 0 || (indexCount > 0 && !indices)) return 0;
	if (name && m_hostMeshes.find(name) == m_hostMeshes.end()) return 0;
	HostMesh mesh;
	mesh.vertices = new GXVkBuffer();
	bool ok = createBuffer(*mesh.vertices, (VkDeviceSize)vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
	if (ok) memcpy(mesh.vertices->mapped, vertices, (size_t)vertexBytes);
	if (ok && indexCount > 0) {
		mesh.indices = new GXVkBuffer();
		ok = createBuffer(*mesh.indices, (VkDeviceSize)indexCount * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
		if (ok) memcpy(mesh.indices->mapped, indices, (size_t)indexCount * sizeof(uint32_t));
		mesh.indexCount = (uint32_t)indexCount;
	}
	if (!ok) {
		delete mesh.vertices; // createBuffer leaves nothing behind when it fails
		delete mesh.indices;
		return 0;
	}
	if (name) hostDeleteMesh(name); // the old buffers, once nothing recorded reads them
	else name = m_hostMeshNext++;
	m_hostMeshes[name] = mesh;
	return name;
}

void GXVkPipeline::hostDeleteMesh(unsigned name)
{
	const auto found = m_hostMeshes.find(name);
	if (found == m_hostMeshes.end()) return;
	if (found->second.vertices) retireHostBuffer(found->second.vertices);
	if (found->second.indices) retireHostBuffer(found->second.indices);
	m_hostMeshes.erase(found);
}

VkPipeline GXVkPipeline::hostPipeline(unsigned program, int blend, bool colorWrite, VkFormat format)
{
	const uint64_t key = (uint64_t)program | ((uint64_t)(blend & 3) << 16) | ((uint64_t)(colorWrite ? 1 : 0) << 18) |
	                     ((uint64_t)format << 32);
	const auto found = m_hostPipelines.find(key);
	if (found != m_hostPipelines.end()) return found->second;
	const VkPipeline pipeline = makeHostPipeline(m_hostPrograms[program - 1], blend, colorWrite, format, m_hostDepth.format, pipelineCache());
	m_pipelinesMade++;
	m_hostPipelines[key] = pipeline; // null too: a failure is reported once, not every frame
	return pipeline;
}

// The pipeline itself: the same for the game's thread and the display thread,
// each with a pipeline cache of its own.
VkPipeline GXVkPipeline::makeHostPipeline(const HostProgram &source, int blend, bool colorWrite, VkFormat format,
                                          VkFormat depthFormat, VkPipelineCache cache)
{
	VkPipelineShaderStageCreateInfo stages[2]{};
	stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = source.vs;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = source.fs;
	stages[0].pName = stages[1].pName = "main";

	const VkVertexInputBindingDescription binding{0, source.stride, VK_VERTEX_INPUT_RATE_VERTEX};
	VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = source.attributeCount;
	vertexInput.pVertexAttributeDescriptions = source.attributes;

	VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE; // the host draws both sides of everything
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	depthStencil.maxDepthBounds = 1.0f;

	// glBlendFunc's two factors, for colour and alpha alike.
	VkPipelineColorBlendAttachmentState attachment{};
	attachment.colorWriteMask = colorWrite ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
	                                         VK_COLOR_COMPONENT_A_BIT : 0;
	attachment.blendEnable = blend != GXVK_HOST_BLEND_OFF ? VK_TRUE : VK_FALSE;
	attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor =
		blend == GXVK_HOST_BLEND_CUT ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
	attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
	VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &attachment;

	const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
	                                        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
	                                        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
	VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dynamic.dynamicStateCount = sizeof(dynamicStates) / sizeof(dynamicStates[0]);
	dynamic.pDynamicStates = dynamicStates;

	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachmentFormats = &format;
	rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = depthFormat;

	VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	info.pNext = &rendering;
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vertexInput;
	info.pInputAssemblyState = &assembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamic;
	info.layout = m_hostLayout;
	VkPipeline pipeline = VK_NULL_HANDLE;
	gxvkOk(vkCreateGraphicsPipelines(m_device, cache, 1, &info, nullptr, &pipeline), "host pipeline");
	return pipeline;
}

GXVkImage *GXVkPipeline::hostSampled(unsigned texture, VkSampler *sampler)
{
	*sampler = m_hostLinear;
	GXVkImage *image = nullptr;
	switch (texture) {
	case GXVK_HOST_IMAGE_COMPOSED: image = const_cast<GXVkImage *>(xrImage(GXImage::Composed, 0, nullptr)); break;
	case GXVK_HOST_IMAGE_WORLD: image = const_cast<GXVkImage *>(xrImage(GXImage::World, 0, nullptr)); break;
	case GXVK_HOST_IMAGE_UI: image = const_cast<GXVkImage *>(xrImage(GXImage::UI, 0, nullptr)); break;
	case GXVK_HOST_IMAGE_STEREO: image = const_cast<GXVkImage *>(xrImage(GXImage::Stereo, 0, nullptr)); break;
	default: {
		const auto found = m_hostTextures.find(texture);
		if (found == m_hostTextures.end()) return nullptr;
		image = &found->second->image;
		if (image->levels > 1) *sampler = m_hostTrilinear;
		break;
	}
	}
	// The game's images were made ready for sampling when the eye began, the
	// host's own when they were filled. One that is neither is not shown.
	return image && image->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? image : nullptr;
}

bool GXVkPipeline::hostBeginEye(VkImage image, VkFormat format, int width, int height, const float *clear)
{
	if (m_hostInPass || image == VK_NULL_HANDLE || width <= 0 || height <= 0 || !createHostResources()) return false;
	// Whatever the game recorded runs first: its images are sampled here. It
	// is handed over and not waited for (m_submitSerial). Everything is
	// waited for where something commands may still name is about to be
	// destroyed below, and where this generation's half of the streaming
	// buffer is half used and the host's draws need room in it. And where the
	// host has drawn both eyes since the last frame boundary and no frame of
	// the game came in between (a loading screen), the host starts the next
	// generation itself: nothing else would.
	const auto known = m_hostEyes.find(gxvkHandleKey(image));
	const bool replaced = known != m_hostEyes.end() && !known->second.own && known->second.image.view != VK_NULL_HANDLE &&
	                      (known->second.image.image != image || known->second.image.format != format ||
	                       known->second.image.width != (uint32_t)width || known->second.image.height != (uint32_t)height);
	const bool resized = m_hostDepth.image != VK_NULL_HANDLE &&
	                     (m_hostDepth.width != (uint32_t)width || m_hostDepth.height != (uint32_t)height);
	if (replaced || resized || m_ringHead - m_ringBase > kRingHalf / 2) {
		if (!submitAndWait()) return false;
	} else if (m_hostEyesInFlight >= 2) {
		if (!frameBoundary()) return false;
	} else if (!submit()) {
		return false;
	}

	HostEye &eye = m_hostEyes[gxvkHandleKey(image)];
	if (!eye.own && (eye.image.image != image || eye.image.format != format || eye.image.width != (uint32_t)width ||
	                 eye.image.height != (uint32_t)height)) {
		if (eye.image.view) vkDestroyImageView(m_device, eye.image.view, nullptr);
		eye.image = GXVkImage{};
		eye.image.image = image;
		eye.image.format = format;
		eye.image.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
		eye.image.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; // as a runtime hands it out
		eye.image.width = (uint32_t)width;
		eye.image.height = (uint32_t)height;
		VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		view.image = image;
		view.viewType = VK_IMAGE_VIEW_TYPE_2D;
		view.format = format;
		view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (!gxvkOk(vkCreateImageView(m_device, &view, nullptr, &eye.image.view), "vkCreateImageView(eye)")) {
			m_hostEyes.erase(gxvkHandleKey(image));
			return false;
		}
	}
	if (m_hostDepth.width != (uint32_t)width || m_hostDepth.height != (uint32_t)height) {
		// Pipelines are built for the depth format, which does not change with the size.
		destroyImage(m_hostDepth);
		const VkFormat depthFormat = pickDepthStencilFormat();
		if (depthFormat == VK_FORMAT_UNDEFINED ||
		    !createImage(m_hostDepth, (uint32_t)width, (uint32_t)height, depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
		                 VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
			destroyImage(m_hostDepth);
			return false;
		}
	}
	m_hostRecording = true;
	const bool recording = beginCommands();
	m_hostRecording = false;
	if (!recording) return false;

	// A pass cannot change an image's layout once it is open: everything the
	// host may sample is made ready now.
	GXVkImage *const sampled[] = {&m_backColor, &m_xrWorld, &m_xrUILayer, &m_eyeColor};
	for (GXVkImage *each : sampled) {
		if (each->image != VK_NULL_HANDLE && each->layout != VK_IMAGE_LAYOUT_UNDEFINED)
			transition(*each, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}
	// The depth buffer is the one the eye before drew with, in a submission
	// that may still be running: this pass starts after it.
	transition(m_cmd, eye.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true);
	transition(m_cmd, m_hostDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, true);

	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = eye.image.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	if (clear) memcpy(color.clearValue.color.float32, clear, 4 * sizeof(float));
	VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	depth.imageView = m_hostDepth.view;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	depth.clearValue.depthStencil = {1.0f, 0};
	GXVkRecBeginRendering begin{};
	begin.cmd = m_cmd;
	begin.area = {{0, 0}, {(uint32_t)width, (uint32_t)height}};
	begin.layers = 1;
	begin.colorCount = 1;
	begin.colors[0] = color;
	begin.depth = begin.stencil = depth;
	record(begin);

	// +y up on screen, as the host's OpenGL matrices have it; the image is
	// stored top row first, which is what a Vulkan swapchain wants.
	const VkViewport viewport{0.0f, (float)height, (float)width, -(float)height, 0.0f, 1.0f};
	const VkRect2D scissor{{0, 0}, {(uint32_t)width, (uint32_t)height}};
	record(GXVkRecViewport{m_cmd, viewport, scissor});
	m_bound = Bound{}; // none of it is the game's state
	m_hostInPass = true;
	m_hostEye = &eye;
	return true;
}

void GXVkPipeline::hostDraw(const GXVkHostDraw &draw)
{
	if (!m_hostInPass || draw.count <= 0 || draw.first < 0 || !draw.program || draw.program > m_hostPrograms.size()) return;
	const HostProgram &program = m_hostPrograms[draw.program - 1];

	VkSampler sampler = VK_NULL_HANDLE;
	GXVkImage *texture = draw.texture ? hostSampled(draw.texture, &sampler) : nullptr;
	if (program.sampler2D || program.samplerArray) {
		// Its texture must be there, and of the kind the shader reads.
		if (!texture || (texture->layers > 1) != program.samplerArray) return;
	}

	VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
	VkDeviceSize vertexAt = 0;
	if (draw.mesh) {
		const auto found = m_hostMeshes.find(draw.mesh);
		if (found == m_hostMeshes.end()) return;
		vertices = found->second.vertices->buffer;
		if (found->second.indices) {
			if ((uint64_t)draw.first + (uint64_t)draw.count > found->second.indexCount) return;
			indices = found->second.indices->buffer;
		} else if (((uint64_t)draw.first + (uint64_t)draw.count) * program.stride > found->second.vertices->size) {
			return;
		}
	} else {
		// Copied into the streaming buffer, after what the frame has put
		// there (hostBeginEye sees to it that at least half is free).
		if (!draw.vertices || draw.vertexBytes <= 0 || m_ring.buffer == VK_NULL_HANDLE) return;
		if (((uint64_t)draw.first + (uint64_t)draw.count) * program.stride > (uint64_t)draw.vertexBytes) return;
		if (m_ringHead + (VkDeviceSize)draw.vertexBytes + 16 > m_ringBase + kRingHalf) {
			if (!m_hostDrawDropped) gxvkLog("host: a draw of %d bytes was left out, the streaming buffer is full", draw.vertexBytes);
			m_hostDrawDropped = true;
			return;
		}
		vertexAt = ringAlloc((VkDeviceSize)draw.vertexBytes, 4);
		memcpy(m_ring.mapped + vertexAt, draw.vertices, (size_t)draw.vertexBytes);
		vertices = m_ring.buffer;
	}

	const VkPipeline pipeline = hostPipeline(draw.program, draw.blend, draw.colorWrite != 0, m_hostEye->image.format);
	if (pipeline == VK_NULL_HANDLE) return;
	const VkCommandBuffer cmd = m_cmd;
	if (m_bound.pipeline != pipeline) {
		record(GXVkRecBindPipeline{cmd, pipeline}, false);
		m_bound.pipeline = pipeline;
	}
	record(GXVkRecDepthState{cmd, draw.depthTest != GXVK_HOST_DEPTH_OFF ? VK_TRUE : VK_FALSE, draw.depthWrite ? VK_TRUE : VK_FALSE,
	                         draw.depthTest == GXVK_HOST_DEPTH_LESS ? VK_COMPARE_OP_LESS :
	                         draw.depthTest == GXVK_HOST_DEPTH_EQUAL ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL},
	       false);
	if (draw.constants && draw.constantBytes > 0) {
		const uint32_t bytes = (uint32_t)(draw.constantBytes > 128 ? 128 : draw.constantBytes) & ~3u;
		recordConstants(cmd, m_hostLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, bytes, draw.constants);
	}
	if (texture) record(GXVkRecTexture{cmd, m_hostLayout, 0, 0, sampler, texture->view}, false);
	record(GXVkRecVertexBuffer{cmd, vertices, vertexAt}, false);
	if (indices != VK_NULL_HANDLE) {
		record(GXVkRecIndexBuffer{cmd, indices, 0, VK_INDEX_TYPE_UINT32}, false);
		record(GXVkRecDrawIndexed{cmd, (uint32_t)draw.count, (uint32_t)draw.first, 0});
	} else {
		record(GXVkRecDraw{cmd, (uint32_t)draw.count, (uint32_t)draw.first});
	}
}

void GXVkPipeline::hostClearDepth()
{
	if (!m_hostInPass) return;
	VkClearAttachment clear{};
	clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	clear.clearValue.depthStencil = {1.0f, 0};
	GXVkRecClear clearing{};
	clearing.cmd = m_cmd;
	clearing.count = 1;
	clearing.attachments[0] = clear;
	clearing.rect = {{{0, 0}, {m_hostDepth.width, m_hostDepth.height}}, 0, 1};
	record(clearing);
}

bool GXVkPipeline::hostEndEye()
{
	if (!m_hostInPass) return false;
	record(GXVkRecEndRendering{m_cmd});
	m_hostInPass = false;
	HostEye *eye = m_hostEye;
	m_hostEye = nullptr;
	// Not waited for: the runtime takes the image in queue order.
	if (!submit()) return false;
	m_settleDue = true;
	m_hostEyesInFlight++;
	m_hostEyesDrawn++;
	if (m_hostEyesDrawn == 1 || m_hostEyesDrawn == 120 || m_hostEyesDrawn % 7200 == 0)
		gxvkLog("host: %u eye images drawn (%ux%u, format %d)", m_hostEyesDrawn, eye->image.width, eye->image.height,
		        (int)eye->image.format);
	// A capture frame (writeCapture) is followed by the two eyes as shown.
	if (m_hostCaptureDue > 0) {
		std::vector<uint8_t> rgba;
		const bool blueFirst = eye->image.format == VK_FORMAT_B8G8R8A8_SRGB || eye->image.format == VK_FORMAT_B8G8R8A8_UNORM;
		const bool read = readImage(eye->image, rgba);
		for (size_t i = 0; read && blueFirst && i + 3 < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
		if (read)
			writePPM(m_hostCaptureDue == 2 ? "gxvk_capture_shown0" : "gxvk_capture_shown1", rgba, (int)eye->image.width,
			         (int)eye->image.height);
		m_hostCaptureDue--;
	}
	return true;
}

void GXVkPipeline::hostForgetImages()
{
	if (!m_deviceReady) return;
	submitAndWait();
	for (auto &entry : m_hostEyes) {
		if (entry.second.own) destroyImage(entry.second.image);
		else if (entry.second.image.view) vkDestroyImageView(m_device, entry.second.image.view, nullptr);
	}
	m_hostEyes.clear();
}

VkImage GXVkPipeline::testEyeImage(VkFormat format, int width, int height)
{
	if (!m_deviceReady || width <= 0 || height <= 0) return VK_NULL_HANDLE;
	HostEye eye;
	eye.own = true;
	if (!createImage(eye.image, (uint32_t)width, (uint32_t)height, format,
	                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                 VK_IMAGE_ASPECT_COLOR_BIT)) {
		destroyImage(eye.image);
		return VK_NULL_HANDLE;
	}
	m_hostEyes[gxvkHandleKey(eye.image.image)] = eye;
	return eye.image.image;
}

bool GXVkPipeline::readEyeImage(VkImage image, std::vector<uint8_t> &rgba, int &width, int &height)
{
	const auto found = m_hostEyes.find(gxvkHandleKey(image));
	if (found == m_hostEyes.end() || m_hostInPass) return false;
	width = (int)found->second.image.width;
	height = (int)found->second.image.height;
	return readImage(found->second.image, rgba);
}

// ---- C entry points (gxvk_host.h) ------------------------------------------

// Null unless this backend is the one in use.
static GXVkPipeline *gxvkHost()
{
#if !defined(GX_NO_GLES)
	static const bool s_vulkan = d3d8gles_UseNativeVulkan();
	if (!s_vulkan) return nullptr;
#endif
	return GXVkPipeline::get();
}

// Either backend: only a file is written.
extern "C" void gxvk_WriteCapture(const char *name, const unsigned char *rgba, int width, int height)
{
	if (!name || !rgba || width <= 0 || height <= 0 || width > 8192 || height > 8192) return;
	const std::vector<uint8_t> copy(rgba, rgba + (size_t)width * (size_t)height * 4);
	GXVkPipeline::get()->writePPM(name, copy, width, height);
}

extern "C" unsigned gxvk_RecorderThread(int *setting)
{
	if (setting) *setting = 0;
	GXVkPipeline *host = gxvkHost();
	return host ? host->recorderThread(setting) : 0;
}

extern "C" bool gxvk_CreateDevice(const GXVkDeviceHooks *hooks, GXVkDeviceInfo *info)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->createDeviceNow(hooks, info);
}
extern "C" unsigned gxvk_HostProgram(const char *vertexGLSL, const char *fragmentGLSL, const int *attributeFloats,
                                     int attributeCount)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->hostProgram(vertexGLSL, fragmentGLSL, attributeFloats, attributeCount) : 0;
}
extern "C" unsigned gxvk_HostTexture(unsigned texture, int width, int height, const unsigned char *rgba, int mipmaps)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->hostTexture(texture, width, height, rgba, mipmaps != 0) : 0;
}
extern "C" void gxvk_HostDeleteTexture(unsigned texture)
{
	if (GXVkPipeline *host = gxvkHost()) host->hostDeleteTexture(texture);
}
extern "C" unsigned gxvk_HostMesh(unsigned mesh, const void *vertices, int vertexBytes, const uint32_t *indices, int indexCount)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->hostMesh(mesh, vertices, vertexBytes, indices, indexCount) : 0;
}
extern "C" void gxvk_HostDeleteMesh(unsigned mesh)
{
	if (GXVkPipeline *host = gxvkHost()) host->hostDeleteMesh(mesh);
}
extern "C" bool gxvk_HostBeginEye(void *image, int format, int width, int height, const float *clearRGBA)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->hostBeginEye((VkImage)image, (VkFormat)format, width, height, clearRGBA);
}
extern "C" void gxvk_HostDraw(const GXVkHostDraw *draw)
{
	GXVkPipeline *host = gxvkHost();
	if (host && draw) host->hostDraw(*draw);
}
extern "C" void gxvk_HostClearDepth(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->hostClearDepth();
}
extern "C" bool gxvk_HostEndEye(void)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->hostEndEye();
}
extern "C" void gxvk_HostForgetImages(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->hostForgetImages();
}
extern "C" void *gxvk_TestEyeImage(int format, int width, int height)
{
	GXVkPipeline *host = gxvkHost();
	return host ? (void *)host->testEyeImage((VkFormat)format, width, height) : nullptr;
}
extern "C" bool gxvk_ReadEyeImage(void *image, unsigned char *rgba, int capacityBytes, int *width, int *height)
{
	GXVkPipeline *host = gxvkHost();
	std::vector<uint8_t> pixels;
	int w = 0, h = 0;
	if (!host || !host->readEyeImage((VkImage)image, pixels, w, h)) return false;
	if (width) *width = w;
	if (height) *height = h;
	if (!rgba || (size_t)capacityBytes < pixels.size()) return false;
	memcpy(rgba, pixels.data(), pixels.size());
	return true;
}
