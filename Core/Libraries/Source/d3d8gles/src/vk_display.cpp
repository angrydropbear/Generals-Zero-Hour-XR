/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
** vk_display.cpp - display mode: the eyes drawn by a thread of their own.
**
** GeneralsX @feature Vulkan 06/12/2026 With debug.gxvk.present set, the XR
** host draws the eyes on a display thread at every refresh of the headset,
** from what the game's thread last published, while the game's thread goes
** on at its own pace. Included by vk_pipeline.cpp; off unless asked for, and
** then nothing in this file runs.
**
** Who owns what:
**  - The game's thread makes the pictures. At Present the frame's eye images
**    are taken out of the renderer (it draws the next frame into others) and
**    the flat images are copied, into a Pictures object nothing writes again.
**    gxvk_Publish ties the latest Pictures to the host's textures and meshes
**    as they are then, and to what the host wants drawn (its payload).
**  - The display thread takes the newest publication whose commands are on
**    the queue, and draws from it with command buffers, a depth buffer,
**    pipelines and a vertex buffer of its own: it never touches the game's
**    generations, its streaming buffer or its memory allocator.
**  - What the display thread is done with comes back in a list; the game's
**    thread frees or reuses it (displayReclaim).
**
** One queue serves both threads (a second queue of the same device gives the
** eyes no precedence on the Quest 3, measured with vk_probe.cpp, build 33:
** they wait behind a world picture all the same). It runs strictly in order.
** So the order is arranged: the frame's commands handed over at Present wait
** (m_parked) and the display thread puts them on the queue itself, right
** behind its eyes, which gives the next eyes nearly a whole refresh before
** anything long is ahead of them.
*/

static int64_t gxvkNanos()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Rule 4 of the queue (debug.gxvk.gateone, vk_pipeline.cpp): from one count of
// frames of eyes, whether rule 3 is to hold from here on. presents: frames the
// game handed over meanwhile; busy: eyes that found commands of the game's
// unfinished on the queue. Rule 3 is taken when the game made fewer than 85
// pictures for 100 refreshes and one frame of eyes in twelve found it in the
// way (a game that is slow on the CPU alone is in nobody's way). It is given
// up when the game has kept up, 93 for 100, and fewer than one frame of eyes
// in four found it in the way, `hold` counts running. (Under rule 3 the eyes
// follow a frame's commands at a whole refresh: finding nothing says little
// there, but finding the game's commands still unfinished says its frames are
// longer than a refresh. Measured, build 40, with the window after the eyes
// 4 ms under rule 3: three eyes in four found them in a match whose frames
// took 13 ms of GPU, none where they took 10. With it 11 ms, build 41: 280 to
// 315 eyes in 360 found them in the lighter match, its frames 9 ms of GPU, and
// rule 3 was never given up; which is why the window under rule 3 is the wide
// one only while the game's side waits for the GPU, gxvkWindowChoice.)
//
// hold is two counts to begin with. (Every change costs the runtime a moment
// to follow, and a game that is behind does not keep up for two seconds by
// chance. Five counts were too many: build 38 was still under rule 3 two
// seconds into the lighter match's measurement, after the replay had been run
// forward to it.) It doubles, up to 64, each time rule 3 is taken again
// within 30 counts of having been given up, and is two again after 120 counts
// without rule 3: a game that sits at the limit keeps up under rule 3 and
// falls behind without it, and went from one to the other 34 times in eight
// minutes of play (build 40), the runtime dropping 5 to 13 frames each time.
static bool gxvkOrderChoice(bool isLong, unsigned eyes, unsigned presents, unsigned busy, GXVkOrder &order)
{
	if (!eyes) return isLong;
	if (!isLong) {
		order.calm = 0;
		if (order.quiet < 1000000) order.quiet++;
		if (order.quiet > 120 || order.hold < 2) order.hold = 2;
		if (!(presents * 100 < eyes * 85 && busy * 12 >= eyes)) return false;
		if (order.quiet <= 30) order.hold = order.hold >= 32 ? 64 : order.hold * 2;
		return true;
	}
	order.calm = presents * 100 >= eyes * 93 && busy * 4 < eyes ? order.calm + 1 : 0;
	if (order.calm < order.hold) return true;
	order.calm = 0;
	order.quiet = 0;
	return false;
}

// The window after the eyes under rule 3 (debug.gxvk.gatewide, vk_pipeline.cpp
// above m_gateWindowLong): from one count of frames of eyes, whether it is to
// be the wide one from here on. elapsed: how long the count took; waited: how
// much of that the game's thread spent blocked on the GPU's fences, at its
// frame boundaries or elsewhere (finish, m_gpuWait). Wide while that was at
// least a fifth of the time. Measured behind the fifth: in the heavy match, a
// game held up by its CPU, 0.4 ms a frame at 46 frames a second, 2% of the
// time (flights 2; then measured with the wait for a parked submission to
// reach the queue in it, which is no longer counted). That a game held up by
// the GPU waits there for most of a frame is expected, not yet measured; D5
// shows the figure (waited=). Taken every count whatever the rule, so that it
// is right when rule 3 is taken. (waited * 5 >= elapsed, put so that it
// cannot overflow.)
static bool gxvkWindowChoice(int64_t elapsedNs, int64_t waitedNs)
{
	return elapsedNs > 0 && waitedNs >= elapsedNs / 5 + (elapsedNs % 5 ? 1 : 0);
}

// The blits of the next warm command buffer (debug.gxvk.warm), from those of
// one the GPU has finished and the microseconds it measured. What is measured
// is the time between its two timestamps, which takes in whatever else had
// the GPU meanwhile (the system's compositor, each refresh): one measurement
// is a few milliseconds off either way (build 44: 8765, 5338, 10209, 6559 and
// 7822 us in a row for 8000, the blits following them up and down). So a
// step is an eighth at most, but for one that took less than half the time
// asked for (the start, or the clock having changed a lot), which may double,
// and one that took more than twice it, which halves.
static int gxvkWarmStep(int blits, int target, int64_t micros)
{
	double factor = micros > 0 ? (double)target / (double)micros : 2.0;
	if (micros * 2 < target) factor = std::min(2.0, factor);
	else if (micros > 2 * (int64_t)target) factor = 0.5;
	else factor = std::min(1.125, std::max(0.875, factor));
	return std::min(512, std::max(1, (int)((double)blits * factor + 0.5)));
}

// ---------------------------------------------------------------------------
// The game's thread: the queue
// ---------------------------------------------------------------------------

// m_gate is held.
bool GXVkPipeline::displaySend(const Submission &sent)
{
	VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
	info.commandBufferCount = sent.count;
	info.pCommandBuffers = sent.buffers;
	const bool ok = gxvkOk(vkQueueSubmit(m_queue, 1, &info, sent.fence), "vkQueueSubmit");
	// What a publication needs is everything up to its serial: after one that
	// did not get onto the queue, no later publication is whole.
	if (!ok && !m_sendFailed) {
		m_sendFailed = true;
		gxvkLog("display: a submission did not get onto the queue; the display thread keeps the last whole picture");
	}
	if (!m_sendFailed) m_sentSerial.store(sent.serial);
	m_sinceComposite++;
	if (sent.present) m_presentsSinceComposite++;
	if (ok) m_worldFence = sent.fence;
	if (ok && sent.present && m_warm > 0) {
		m_warmEyes.store(0);
		m_warmRun.store(0);
	}
	return ok;
}

// m_gate is held. Whether the GPU has finished everything the game's thread
// has put on the queue. The first call that finds it so is traced (GAME_DONE,
// a = 0): a look, not a signal, so the GPU finished at that time or before.
bool GXVkPipeline::displayGpuIdle(uint32_t thread)
{
	if (m_worldFence == VK_NULL_HANDLE) return true;
	if (vkGetFenceStatus(m_device, m_worldFence) != VK_SUCCESS) return false;
	m_worldFence = VK_NULL_HANDLE;
	trace(GXVK_TRACE_GAME_DONE, thread, 0);
	return true;
}

// m_gate is held. Whether the warm work handed over last has finished (or
// there is none); a fence found signalled is forgotten.
bool GXVkPipeline::displayWarmIdle()
{
	if (m_warmTestBusy.load()) return false;
	if (m_warmFence == VK_NULL_HANDLE) return true;
	if (vkGetFenceStatus(m_device, m_warmFence) != VK_SUCCESS) return false;
	m_warmFence = VK_NULL_HANDLE;
	return true;
}

// The game's thread, before it resets fences it has waited for.
void GXVkPipeline::displayForget(const std::vector<VkFence> &fences)
{
	std::lock_guard<std::mutex> hold(m_gate);
	for (const VkFence fence : fences) {
		if (fence != m_worldFence) continue;
		m_worldFence = VK_NULL_HANDLE;
		trace(GXVK_TRACE_GAME_DONE, 0, 1); // learnt by waiting for it (a = 1)
	}
}

// m_gate is held. all: everything that waits goes on. Otherwise (behind the
// display thread's eyes, debug.gxvk.gateone): up to the second Present, which
// waits for the eyes after these with whatever is behind it.
void GXVkPipeline::displayFlushParked(bool all, int why, uint32_t thread)
{
	const auto send = [&](const Submission &parked) {
		displaySend(parked);
		if (parked.present) trace(GXVK_TRACE_PRESENT_ON, thread, (int64_t)parked.serial, why);
	};
	if (all) m_gateShut = false;
	if (!all && m_gateOne >= 2) {
		// What is not a frame's end waited only for the eyes' frame to end.
		// Then one Present with what follows it, and that only with the GPU
		// free of the game's commands; and, but right behind the eyes, free of
		// warm work as well (a Present that waits for it goes on at the next
		// eyes' frame end, or as soon as it has finished).
		const bool idle = displayGpuIdle(thread) && (m_warm <= 0 || why == 0 || displayWarmIdle());
		size_t sent = 0;
		while (sent < m_parked.size() && !m_parked[sent].present) send(m_parked[sent++]);
		if (idle && sent < m_parked.size()) {
			send(m_parked[sent++]);
			while (sent < m_parked.size() && !m_parked[sent].present) send(m_parked[sent++]);
		}
		m_parked.erase(m_parked.begin(), m_parked.begin() + (ptrdiff_t)sent);
		if (sent && !m_parked.empty()) m_parkedSince = gxvkNanos();
		return;
	}
	size_t sent = 0;
	for (; sent < m_parked.size(); sent++) {
		if (!all && m_gateOne == 1 && m_parked[sent].present && m_presentsSinceComposite > 0) break;
		send(m_parked[sent]);
	}
	m_parked.erase(m_parked.begin(), m_parked.begin() + (ptrdiff_t)sent);
	if (!m_parked.empty()) m_parkedSince = gxvkNanos();
}

// submit()'s way onto the queue in display mode.
bool GXVkPipeline::displayQueueSubmit(Submission &sent)
{
	sent.serial = ++m_sendSerial;
	sent.present = m_gatePresent;
	const int64_t now = gxvkNanos();
	std::lock_guard<std::mutex> hold(m_gate);
	if (sent.present) m_orderPresents++;
	// Nobody came for them (the display thread is not drawing): on they go.
	if (!m_parked.empty() && now - m_parkedSince > (m_gateOne >= 2 ? 50000000 : 25000000)) {
		displayFlushParked(true, 2, 0);
		m_gateForced++;
	}
	// Behind something that waits, everything waits: the order is the game's.
	bool park = !m_parked.empty(), warm = false;
	const int64_t since = now - m_lastComposite;
	if (!park && m_gateShut && since < 30000000) {
		park = true; // whatever it is: the eyes' frame has not ended
	} else if (!park && m_gatePresent && m_gateWindow >= 0) {
		if (since >= 30000000) park = false; // the display thread is not drawing
		else if (m_gateOne >= 2) {
			park = since > gateWindow() || !displayGpuIdle(0);
			// Nor behind warm work still on the GPU: the frame would start late.
			if (!park && m_warm > 0 && !displayWarmIdle()) park = warm = true;
		} else park = since > m_gateWindow || (m_gateOne && m_presentsSinceComposite > 0);
	}
	if (warm) m_warmWaited++;
	if (sent.present) trace(GXVK_TRACE_PRESENT_IN, 0, (int64_t)sent.serial, warm ? 2 : park ? 1 : 0, since);
	if (park) {
		if (m_parked.empty()) m_parkedSince = now;
		m_parked.push_back(sent);
		m_gateHeld++;
		return true;
	}
	if (m_gatePresent) m_gateDirect++;
	else m_gateOther++;
	return displaySend(sent);
}

// Before the game's thread waits for submissions: one that is still waiting
// for the display thread's eyes is given a refresh to be taken, then sent.
void GXVkPipeline::displayBeforeWait(const std::vector<Submission> &submissions)
{
	std::unique_lock<std::mutex> hold(m_gate);
	const auto waiting = [&]() {
		for (const Submission &parked : m_parked) {
			for (const Submission &sent : submissions) {
				if (parked.fence == sent.fence) return true;
			}
		}
		return false;
	};
	if (!waiting()) return;
	m_gateTaken.wait_for(hold, std::chrono::milliseconds(m_gateOne >= 2 ? 50 : 16), [&]() { return !waiting(); });
	if (waiting()) {
		displayFlushParked(true, 2, 0);
		m_gateForced++;
	}
}

// ---------------------------------------------------------------------------
// The game's thread: pictures and publications
// ---------------------------------------------------------------------------

// An image no publication names any more. Commands of the game's own may
// still be on their way to it or from it, so it goes the way a replaced
// texture does: when its generation has finished.
void GXVkPipeline::displayRetireImage(GXVkImage &image)
{
	if (!image.image) return;
	GXVkTexture *wrapper = new GXVkTexture();
	wrapper->image = image;
	m_retiredTextures.push_back(wrapper);
	image = GXVkImage{};
}

void GXVkPipeline::displayDropPictures(Pictures *pictures)
{
	if (!pictures || --pictures->refs > 0) return;
	if (pictures->stereo.image) {
		if (pictures->stereo.width == m_eyeColor.width && pictures->stereo.height == m_eyeColor.height && m_eyePool.size() < 4)
			m_eyePool.push_back(pictures->stereo);
		else
			displayRetireImage(pictures->stereo);
	}
	for (GXVkImage *flat : {&pictures->ui, &pictures->world, &pictures->composed}) {
		if (!flat->image) continue;
		if (flat->width == m_backColor.width && flat->height == m_backColor.height && flat->format == m_backColor.format &&
		    m_flatPool.size() < 8)
			m_flatPool.push_back(*flat);
		else
			displayRetireImage(*flat);
	}
	delete pictures;
}

// What the display thread has handed back.
void GXVkPipeline::displayReclaim()
{
	std::vector<Publication *> back;
	{
		std::lock_guard<std::mutex> hold(m_published);
		back.swap(m_pubReturned);
	}
	for (Publication *publication : back) {
		displayDropPictures(publication->pictures);
		for (auto &entry : publication->textures) {
			GXVkTexture *texture = entry.second;
			if (--texture->displayRefs == 0 && texture->displayOrphan) m_retiredTextures.push_back(texture);
		}
		for (auto &entry : publication->meshes) {
			for (GXVkBuffer *buffer : {entry.second.vertices, entry.second.indices}) {
				if (buffer && --buffer->displayRefs == 0 && buffer->displayOrphan) m_retired.push_back(buffer);
			}
		}
		if (publication->release) publication->release(publication->payload);
		delete publication;
	}
}

// From present(), before the frame's commands are handed over: what this
// frame made for the host becomes a Pictures of its own. The rules for what
// is valid are xrImage's, as they will stand once Present is through.
void GXVkPipeline::displayCapture()
{
	displayReclaim();
	GXWorldElision after = m_xrElision;
	after.publish(m_xrStereoReady, m_xrUI);
	const bool composed = after.composedComplete;
	const bool world = m_xrWorldValid && !after.pendingMissing && after.composedComplete;

	Pictures *pictures = new Pictures();
	pictures->refs = 1; // m_pictures
	endPass();
	endEyePass();
	const auto copy = [&](GXVkImage &from, GXVkImage &to) {
		if (!from.image || from.layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
		while (!m_flatPool.empty() && !to.image) {
			GXVkImage spare = m_flatPool.back();
			m_flatPool.pop_back();
			if (spare.width == from.width && spare.height == from.height && spare.format == from.format) to = spare;
			else displayRetireImage(spare);
		}
		if (!to.image &&
		    !createImage(to, from.width, from.height, from.format,
		                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		                 VK_IMAGE_ASPECT_COLOR_BIT)) {
			destroyImage(to);
			to = GXVkImage{};
			return;
		}
		if (!beginCommands()) {
			displayRetireImage(to);
			return;
		}
		const VkImageLayout before = from.layout;
		transition(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		transition(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkImageCopy region{};
		region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.extent = {from.width, from.height, 1};
		record(GXVkRecCopyImage{m_cmd, from.image, to.image, region});
		transition(to, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		transition(from, before);
	};
	if (composed) copy(m_backColor, pictures->composed);
	if (world) copy(m_xrWorld, pictures->world);
	copy(m_xrUILayer, pictures->ui);

	// The eye images change hands; the renderer draws the next frame into
	// another pair (every stereo frame starts by emptying them).
	if (m_xrStereoReady && m_eyeColor.image && m_eyeColor.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
		GXVkImage next;
		while (!m_eyePool.empty() && !next.image) {
			GXVkImage spare = m_eyePool.back();
			m_eyePool.pop_back();
			if (spare.width == m_eyeColor.width && spare.height == m_eyeColor.height && spare.format == m_eyeColor.format) next = spare;
			else displayRetireImage(spare);
		}
		if (next.image ||
		    createImage(next, m_eyeColor.width, m_eyeColor.height, m_eyeColor.format,
		                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
		                VK_IMAGE_ASPECT_COLOR_BIT, 1, nullptr, 2)) {
			pictures->stereo = m_eyeColor;
			m_eyeColor = next;
			m_eyeClear = true;
		} else {
			destroyImage(next);
			gxvkLog("display: no second pair of eye images; this frame's world is not shown");
		}
	}

	Pictures *before = m_pictures;
	m_pictures = pictures;
	m_stereoHanded = pictures->stereo.image != VK_NULL_HANDLE;
	displayDropPictures(before);
}

void GXVkPipeline::displayPublish(void *payload, void (*release)(void *))
{
	if (!m_present || !m_deviceReady) {
		if (release) release(payload);
		return;
	}
	displayReclaim();
	// Whatever the host filled since the frame was handed over (a panel's
	// texture) goes with it: this publication may name it.
	submit();
	Publication *publication = new Publication();
	publication->pictures = m_pictures;
	if (m_pictures) m_pictures->refs++;
	for (auto &entry : m_hostTextures) {
		publication->textures.emplace(entry.first, entry.second);
		entry.second->displayRefs++;
	}
	for (auto &entry : m_hostMeshes) {
		publication->meshes.emplace(entry.first, entry.second);
		if (entry.second.vertices) entry.second.vertices->displayRefs++;
		if (entry.second.indices) entry.second.indices->displayRefs++;
	}
	publication->need = m_sendSerial;
	publication->payload = payload;
	publication->release = release;
	publication->serial = ++m_pubSerial;
	bool unseen = false;
	std::lock_guard<std::mutex> hold(m_published);
	// The oldest may be the one the display thread can take now, the newest
	// is the one it should end up with. What is in between stays as well, as
	// far as the game's thread can be ahead of the queue: with frames in
	// flight (debug.gxvk.flights) it has handed over one or two frames whose
	// commands still wait for the eyes, those go onto the queue one refresh
	// after the other, and each is then the newest picture the display thread
	// can take. (Build 40 kept two, and the one in between went back unseen:
	// of a game held to 56 frames a second the eyes showed 28, of 50 in a
	// match played, 26.) Beyond that, with nobody taking them (the display
	// thread is not drawing), the newest but one goes back.
	if (m_pubPending.size() >= m_flightDepth + 2) {
		m_pubReturned.push_back(m_pubPending.back());
		m_pubPending.pop_back();
		m_pubDropped++;
		unseen = true;
	}
	m_pubPending.push_back(publication);
	trace(GXVK_TRACE_PUBLISH, 0, publication->serial, unseen ? 1 : 0);
}

// The rig: an eye image the display thread drew, read on the game's thread
// while the display thread rests.
bool GXVkPipeline::displayReadEye(VkImage image, std::vector<uint8_t> &rgba, int &width, int &height)
{
	displayReclaim();
	const auto found = m_hostEyes.find(gxvkHandleKey(image));
	if (found == m_hostEyes.end() || !found->second.own) return false;
	found->second.image.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; // as the display thread left it
	width = (int)found->second.image.width;
	height = (int)found->second.image.height;
	return readImage(found->second.image, rgba);
}

// ---------------------------------------------------------------------------
// The display thread
// ---------------------------------------------------------------------------

bool GXVkPipeline::displayCreate()
{
	Display &d = m_display;
	if (d.ready) return true;
	if (d.failed || !m_deviceReady || m_hostLayout == VK_NULL_HANDLE) return false;
	d.failed = true; // until everything below exists

	VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool.queueFamilyIndex = m_queueFamily;
	if (!gxvkOk(vkCreateCommandPool(m_device, &pool, nullptr, &d.pool), "display command pool")) return false;
	for (DisplayFrame &frame : d.frames) {
		VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		alloc.commandPool = d.pool;
		alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		alloc.commandBufferCount = 1;
		VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (!gxvkOk(vkAllocateCommandBuffers(m_device, &alloc, &frame.cmd), "display command buffer") ||
		    !gxvkOk(vkCreateFence(m_device, &fence, nullptr, &frame.fence), "display fence"))
			return false;
	}
	// A cache of its own: a pipeline cache is one thread's at a time.
	VkPipelineCacheCreateInfo cache{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	if (!gxvkOk(vkCreatePipelineCache(m_device, &cache, nullptr, &d.cache), "display pipeline cache")) return false;

	// The vertices of draws that bring their own, a share for each frame.
	// Memory straight from the device: the allocator is the game's thread's.
	VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	buffer.size = kDisplayVertexBytes * kDisplayFrames;
	buffer.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (!gxvkOk(vkCreateBuffer(m_device, &buffer, nullptr, &d.vertices), "display vertex buffer")) return false;
	VkMemoryRequirements need{};
	vkGetBufferMemoryRequirements(m_device, d.vertices, &need);
	uint32_t type = 0;
	if (!findMemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) return false;
	VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	memory.allocationSize = need.size;
	memory.memoryTypeIndex = type;
	void *mapped = nullptr;
	if (!gxvkOk(vkAllocateMemory(m_device, &memory, nullptr, &d.vertexMemory), "display vertex memory") ||
	    !gxvkOk(vkBindBufferMemory(m_device, d.vertices, d.vertexMemory, 0), "display vertex bind") ||
	    !gxvkOk(vkMapMemory(m_device, d.vertexMemory, 0, VK_WHOLE_SIZE, 0, &mapped), "display vertex map"))
		return false;
	d.vertexMapped = (uint8_t *)mapped;
	d.depthFormat = pickDepthStencilFormat();
	if (d.depthFormat == VK_FORMAT_UNDEFINED) return false;
	d.failed = false;
	d.ready = true;
	return true;
}

// Frames of the display thread's own that the GPU has finished: their command
// buffers are free again, and what they drew from is let go of.
void GXVkPipeline::displayCollect(bool wait)
{
	Display &d = m_display;
	for (DisplayFrame &frame : d.frames) {
		if (!frame.busy) continue;
		const VkResult status = wait ? vkWaitForFences(m_device, 1, &frame.fence, VK_TRUE, 5000000000ull) :
		                               vkGetFenceStatus(m_device, frame.fence);
		if (status != VK_SUCCESS) continue;
		vkResetFences(m_device, 1, &frame.fence);
		frame.busy = false;
		if (frame.publication) frame.publication->uses--;
		frame.publication = nullptr;
	}
	for (int i = 0; i < kWarmSlots; i++) {
		WarmSlot &slot = d.warm[i];
		if (!slot.busy) continue;
		const VkResult status = wait ? vkWaitForFences(m_device, 1, &slot.fence, VK_TRUE, 5000000000ull) :
		                               vkGetFenceStatus(m_device, slot.fence);
		if (status != VK_SUCCESS) continue;
		{
			// Before it is reset: the game's thread looks at it (displayWarmIdle).
			// No caller of this one holds the gate.
			std::lock_guard<std::mutex> hold(m_gate);
			if (m_warmFence == slot.fence) m_warmFence = VK_NULL_HANDLE;
		}
		vkResetFences(m_device, 1, &slot.fence);
		slot.busy = false;
		displayWarmMeasured(slot, i);
	}
	if (d.retiring.empty()) return;
	std::lock_guard<std::mutex> hold(m_published);
	for (size_t i = 0; i < d.retiring.size();) {
		if (d.retiring[i]->uses > 0) {
			i++;
			continue;
		}
		m_pubReturned.push_back(d.retiring[i]);
		d.retiring.erase(d.retiring.begin() + (ptrdiff_t)i);
	}
}

// The newest publication whose commands are on the queue becomes the current
// one. Its payload (null before the first) stays good until the next call.
void *GXVkPipeline::displayAcquire(unsigned *serial)
{
	Display &d = m_display;
	displayCollect(false);
	const uint64_t sent = m_sentSerial.load();
	{
		std::lock_guard<std::mutex> hold(m_published);
		int newest = -1;
		for (size_t i = 0; i < m_pubPending.size(); i++) {
			if (m_pubPending[i]->need <= sent) newest = (int)i;
		}
		if (newest >= 0) {
			Publication *before = d.current;
			d.current = m_pubPending[(size_t)newest];
			for (int i = 0; i < newest; i++) m_pubReturned.push_back(m_pubPending[(size_t)i]);
			m_pubPending.erase(m_pubPending.begin(), m_pubPending.begin() + newest + 1);
			if (before) {
				if (before->uses > 0) d.retiring.push_back(before);
				else m_pubReturned.push_back(before);
			}
			d.taken++;
		}
	}
	if (serial) *serial = d.current ? d.current->serial : 0;
	return d.current ? d.current->payload : nullptr;
}

bool GXVkPipeline::displayBegin()
{
	Display &d = m_display;
	if (d.open || !displayCreate()) return false;
	displayCollect(false);
	int free = -1;
	for (int i = 0; i < kDisplayFrames && free < 0; i++) {
		if (!d.frames[i].busy) free = i;
	}
	if (free < 0) {
		displayCollect(true);
		for (int i = 0; i < kDisplayFrames && free < 0; i++) {
			if (!d.frames[i].busy) free = i;
		}
		if (free < 0) return false;
	}
	DisplayFrame &frame = d.frames[free];
	vkResetCommandBuffer(frame.cmd, 0);
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!gxvkOk(vkBeginCommandBuffer(frame.cmd, &begin), "vkBeginCommandBuffer(display)")) return false;
	d.frame = free;
	d.open = true;
	d.inPass = false;
	d.vertexHead = kDisplayVertexBytes * (VkDeviceSize)free;
	d.vertexEnd = d.vertexHead + kDisplayVertexBytes;
	frame.publication = d.current;
	if (d.current) d.current->uses++;
	return true;
}

bool GXVkPipeline::displayBeginEye(VkImage image, VkFormat format, int width, int height, const float *clear)
{
	Display &d = m_display;
	if (!d.open || d.inPass || image == VK_NULL_HANDLE || width <= 0 || height <= 0) return false;
	const VkCommandBuffer cmd = d.frames[d.frame].cmd;
	DisplayEye &eye = d.eyes[gxvkHandleKey(image)];
	if (eye.view == VK_NULL_HANDLE || eye.format != format || eye.width != (uint32_t)width || eye.height != (uint32_t)height) {
		// A swapchain's images do not change while it lives; one seen anew under
		// an old handle belongs to a new swapchain (displayForgetImages was due).
		if (eye.view) return false;
		VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		view.image = image;
		view.viewType = VK_IMAGE_VIEW_TYPE_2D;
		view.format = format;
		view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (!gxvkOk(vkCreateImageView(m_device, &view, nullptr, &eye.view), "vkCreateImageView(display eye)")) {
			d.eyes.erase(gxvkHandleKey(image));
			return false;
		}
		eye.format = format;
		eye.width = (uint32_t)width;
		eye.height = (uint32_t)height;
	}
	if (d.depthWidth != (uint32_t)width || d.depthHeight != (uint32_t)height) {
		if (d.depth) {
			// Only between frames: nothing recorded in this one may name the old one.
			if (d.eyeWidth) return false;
			displayCollect(true);
			vkDestroyImageView(m_device, d.depthView, nullptr);
			vkDestroyImage(m_device, d.depth, nullptr);
			vkFreeMemory(m_device, d.depthMemory, nullptr);
			d.depth = VK_NULL_HANDLE;
			d.depthView = VK_NULL_HANDLE;
			d.depthMemory = VK_NULL_HANDLE;
			d.depthWidth = d.depthHeight = 0;
		}
		VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = d.depthFormat;
		info.extent = {(uint32_t)width, (uint32_t)height, 1};
		info.mipLevels = info.arrayLayers = 1;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
		if (!gxvkOk(vkCreateImage(m_device, &info, nullptr, &d.depth), "display depth image")) return false;
		VkMemoryRequirements need{};
		vkGetImageMemoryRequirements(m_device, d.depth, &need);
		uint32_t type = 0;
		VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		memory.allocationSize = need.size;
		VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		view.image = d.depth;
		view.viewType = VK_IMAGE_VIEW_TYPE_2D;
		view.format = d.depthFormat;
		view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
		const bool ok = findMemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type) &&
		                (memory.memoryTypeIndex = type, true) &&
		                gxvkOk(vkAllocateMemory(m_device, &memory, nullptr, &d.depthMemory), "display depth memory") &&
		                gxvkOk(vkBindImageMemory(m_device, d.depth, d.depthMemory, 0), "display depth bind") &&
		                gxvkOk(vkCreateImageView(m_device, &view, nullptr, &d.depthView), "display depth view");
		if (!ok) {
			if (d.depthView) vkDestroyImageView(m_device, d.depthView, nullptr);
			vkDestroyImage(m_device, d.depth, nullptr);
			if (d.depthMemory) vkFreeMemory(m_device, d.depthMemory, nullptr);
			d.depth = VK_NULL_HANDLE;
			d.depthView = VK_NULL_HANDLE;
			d.depthMemory = VK_NULL_HANDLE;
			return false;
		}
		d.depthWidth = (uint32_t)width;
		d.depthHeight = (uint32_t)height;
	}

	// Both start from nothing (they are cleared): no earlier layout is named,
	// only that this pass comes after whatever used them before.
	VkImageMemoryBarrier barriers[2]{};
	barriers[0].sType = barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barriers[0].srcQueueFamilyIndex = barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barriers[1].srcQueueFamilyIndex = barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barriers[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	barriers[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	barriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barriers[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barriers[0].image = image;
	barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	barriers[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	barriers[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barriers[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	barriers[1].image = d.depth;
	barriers[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
	const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
	                                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	vkCmdPipelineBarrier(cmd, stages, stages, 0, 0, nullptr, 0, nullptr, 2, barriers);

	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = eye.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	if (clear) memcpy(color.clearValue.color.float32, clear, 4 * sizeof(float));
	VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	depth.imageView = d.depthView;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	depth.clearValue.depthStencil = {1.0f, 0};
	VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
	rendering.renderArea = {{0, 0}, {(uint32_t)width, (uint32_t)height}};
	rendering.layerCount = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments = &color;
	rendering.pDepthAttachment = &depth;
	rendering.pStencilAttachment = &depth;
	vkCmdBeginRendering(cmd, &rendering);
	// +y up on screen, as the host's matrices have it (hostBeginEye).
	const VkViewport viewport{0.0f, (float)height, (float)width, -(float)height, 0.0f, 1.0f};
	const VkRect2D scissor{{0, 0}, {(uint32_t)width, (uint32_t)height}};
	vkCmdSetViewport(cmd, 0, 1, &viewport);
	vkCmdSetScissor(cmd, 0, 1, &scissor);
	d.inPass = true;
	d.bound = VK_NULL_HANDLE;
	d.eyeFormat = format;
	d.eyeWidth = (uint32_t)width;
	d.eyeHeight = (uint32_t)height;
	return true;
}

VkPipeline GXVkPipeline::displayPipeline(unsigned program, int blend, bool colorWrite, VkFormat format)
{
	Display &d = m_display;
	const uint64_t key = (uint64_t)program | ((uint64_t)(blend & 3) << 16) | ((uint64_t)(colorWrite ? 1 : 0) << 18) |
	                     ((uint64_t)format << 32);
	const auto found = d.pipelines.find(key);
	if (found != d.pipelines.end()) return found->second;
	const VkPipeline pipeline = makeHostPipeline(d.programs[program - 1], blend, colorWrite, format, d.depthFormat, d.cache);
	d.pipelines[key] = pipeline; // null too: a failure is reported once, not every frame
	return pipeline;
}

// hostDraw, from the current publication and into the display thread's own
// command buffer.
void GXVkPipeline::displayDraw(const GXVkHostDraw &draw)
{
	Display &d = m_display;
	if (!d.inPass || draw.count <= 0 || draw.first < 0 || !draw.program) return;
	if (draw.program > d.programs.size()) {
		std::lock_guard<std::mutex> hold(m_hostProgramLock);
		d.programs = m_hostPrograms;
		if (draw.program > d.programs.size()) return;
	}
	const HostProgram &program = d.programs[draw.program - 1];
	const Publication *publication = d.frames[d.frame].publication;
	const VkCommandBuffer cmd = d.frames[d.frame].cmd;

	VkSampler sampler = m_hostLinear;
	const GXVkImage *texture = nullptr;
	if (draw.texture && publication) {
		const Pictures *pictures = publication->pictures;
		switch (draw.texture) {
		case GXVK_HOST_IMAGE_COMPOSED: texture = pictures ? &pictures->composed : nullptr; break;
		case GXVK_HOST_IMAGE_WORLD: texture = pictures ? &pictures->world : nullptr; break;
		case GXVK_HOST_IMAGE_UI: texture = pictures ? &pictures->ui : nullptr; break;
		case GXVK_HOST_IMAGE_STEREO: texture = pictures ? &pictures->stereo : nullptr; break;
		default: {
			const auto found = publication->textures.find(draw.texture);
			if (found != publication->textures.end()) {
				texture = &found->second->image;
				if (texture->levels > 1) sampler = m_hostTrilinear;
			}
			break;
		}
		}
		if (texture && texture->image == VK_NULL_HANDLE) texture = nullptr;
	}
	if (program.sampler2D || program.samplerArray) {
		// Its texture must be there, and of the kind the shader reads.
		if (!texture || (texture->layers > 1) != program.samplerArray) return;
	}

	VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
	VkDeviceSize vertexAt = 0;
	if (draw.mesh) {
		if (!publication) return;
		const auto found = publication->meshes.find(draw.mesh);
		if (found == publication->meshes.end()) return;
		vertices = found->second.vertices->buffer;
		if (found->second.indices) {
			if ((uint64_t)draw.first + (uint64_t)draw.count > found->second.indexCount) return;
			indices = found->second.indices->buffer;
		} else if (((uint64_t)draw.first + (uint64_t)draw.count) * program.stride > found->second.vertices->size) {
			return;
		}
	} else {
		if (!draw.vertices || draw.vertexBytes <= 0) return;
		if (((uint64_t)draw.first + (uint64_t)draw.count) * program.stride > (uint64_t)draw.vertexBytes) return;
		const VkDeviceSize at = (d.vertexHead + 3) & ~(VkDeviceSize)3;
		if (at + (VkDeviceSize)draw.vertexBytes > d.vertexEnd) {
			if (!d.dropped) gxvkLog("display: a draw of %d bytes was left out, the frame's vertex buffer is full", draw.vertexBytes);
			d.dropped = true;
			return;
		}
		memcpy(d.vertexMapped + at, draw.vertices, (size_t)draw.vertexBytes);
		d.vertexHead = at + (VkDeviceSize)draw.vertexBytes;
		vertexAt = at;
		vertices = d.vertices;
	}

	const VkPipeline pipeline = displayPipeline(draw.program, draw.blend, draw.colorWrite != 0, d.eyeFormat);
	if (pipeline == VK_NULL_HANDLE) return;
	if (d.bound != pipeline) {
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		d.bound = pipeline;
	}
	vkCmdSetDepthTestEnable(cmd, draw.depthTest != GXVK_HOST_DEPTH_OFF ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthWriteEnable(cmd, draw.depthWrite ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthCompareOp(cmd, draw.depthTest == GXVK_HOST_DEPTH_LESS ? VK_COMPARE_OP_LESS :
	                            draw.depthTest == GXVK_HOST_DEPTH_EQUAL ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL);
	if (draw.constants && draw.constantBytes > 0) {
		const uint32_t bytes = (uint32_t)(draw.constantBytes > 128 ? 128 : draw.constantBytes) & ~3u;
		vkCmdPushConstants(cmd, m_hostLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, bytes, draw.constants);
	}
	if (texture) {
		const VkDescriptorImageInfo image{sampler, texture->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
		VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		write.dstBinding = 0;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &image;
		m_pushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_hostLayout, 0, 1, &write);
	}
	vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &vertexAt);
	if (indices != VK_NULL_HANDLE) {
		vkCmdBindIndexBuffer(cmd, indices, 0, VK_INDEX_TYPE_UINT32);
		vkCmdDrawIndexed(cmd, (uint32_t)draw.count, 1, (uint32_t)draw.first, 0, 0);
	} else {
		vkCmdDraw(cmd, (uint32_t)draw.count, 1, (uint32_t)draw.first, 0);
	}
}

void GXVkPipeline::displayClearDepth()
{
	Display &d = m_display;
	if (!d.inPass) return;
	VkClearAttachment clear{};
	clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	clear.clearValue.depthStencil = {1.0f, 0};
	const VkClearRect rect{{{0, 0}, {d.eyeWidth, d.eyeHeight}}, 0, 1};
	vkCmdClearAttachments(d.frames[d.frame].cmd, 1, &clear, 1, &rect);
}

void GXVkPipeline::displayEndEye()
{
	Display &d = m_display;
	if (!d.inPass) return;
	vkCmdEndRendering(d.frames[d.frame].cmd);
	d.inPass = false;
}

// The frame's eyes go onto the queue, and right behind them whatever of the
// game's was waiting for exactly this.
bool GXVkPipeline::displaySubmit()
{
	Display &d = m_display;
	if (!d.open) return false;
	displayEndEye();
	d.open = false;
	d.eyeWidth = d.eyeHeight = 0;
	DisplayFrame &frame = d.frames[d.frame];
	bool ok = gxvkOk(vkEndCommandBuffer(frame.cmd), "vkEndCommandBuffer(display)");
	unsigned held = 0, direct = 0, forced = 0;
	int changed = 0; // rule 4 took rule 3 (1) or gave it up (-1)
	unsigned countEyes = 0, countPresents = 0, countBusy = 0, countHold = 0;
	// Recorded before the gate is taken, which the game's thread may be
	// waiting for; handed over below only if it is still wanted then.
	const int warmSlot = ok && m_warm > 0 ? displayWarmRecord() : -1;
	{
		std::lock_guard<std::mutex> hold(m_gate);
		if (ok) {
			VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			info.commandBufferCount = 1;
			info.pCommandBuffers = &frame.cmd;
			ok = gxvkOk(vkQueueSubmit(m_queue, 1, &info, frame.fence), "vkQueueSubmit(display)");
			if (ok && m_warm > 0) m_warmEyes.fetch_add(1);
		}
		m_lastComposite = gxvkNanos();
		frame.submitted = m_lastComposite;
		// What these eyes found of the game's before them; and after 72 frames
		// of eyes, which rule holds from here on (rule 4).
		const bool counted = ok && m_gateOne >= 2 && m_gateWindow >= 0;
		const int busy = counted || (ok && m_trace) ? (displayGpuIdle(1) ? 0 : 1) : 0;
		// The trace (EYES_SENT): the rule as it held for these eyes, and the
		// publication they show. Its time is also what their EYES_DONE names.
		if (ok && m_trace)
			m_traceEyesSent = trace(GXVK_TRACE_EYES_SENT, 1, m_gateOne < 2 ? (m_gateOne > 0 ? 1 : 0) : gateBehind() ? 3 : 2, busy,
			                        frame.publication ? (int64_t)frame.publication->serial : -1);
		if (counted) {
			if (!m_orderSince) {
				// A count begins, the first or the first after a rest: what the
				// game's thread waited before it, and the Presents it handed over,
				// are not the count's.
				m_orderSince = m_lastComposite;
				m_gpuWaitAllNs += gpuWaitTake(m_lastComposite);
				m_orderPresents = 0;
			}
			m_orderEyes++;
			if (busy) {
				m_orderBusy++;
				m_orderBusyAll++;
			}
			if (m_orderEyes >= 72) {
				// What the game's thread waited in this count, a wait still running
				// up to now (the rest of it goes to the next count).
				const int64_t waited = gpuWaitTake(m_lastComposite);
				m_gpuWaitAllNs += waited;
				// With one generation in flight a boundary waits for the generation
				// that ended at the boundary before (none at the first, or after
				// everything was waited for), which the gate may have held back for
				// the eyes until moments before (heavy match, build 39: 0.9 ms a
				// frame against 0.4 with two in flight): the gate's own doing would
				// count as the GPU's. Never wide.
				const bool wideBefore = m_gateWide;
				m_gateWide = m_flightDepth >= 2 && gxvkWindowChoice(m_lastComposite - m_orderSince, waited);
				if (m_gateWide != wideBefore) trace(GXVK_TRACE_WIDE, 1, m_gateWide ? 1 : 0, waited, m_lastComposite - m_orderSince);
				m_orderSince = m_lastComposite;
				if (m_gateOne >= 4) {
					const bool before = m_gateLong;
					m_gateLong = gxvkOrderChoice(before, m_orderEyes, m_orderPresents, m_orderBusy, m_order);
					if (m_gateLong != before) {
						trace(GXVK_TRACE_ORDER, 1, m_gateLong ? 3 : 2, m_orderEyes, m_orderPresents);
						changed = m_gateLong ? 1 : -1;
						countEyes = m_orderEyes;
						countPresents = m_orderPresents;
						countBusy = m_orderBusy;
						countHold = m_order.hold;
						m_orderChanges++;
					}
				}
				m_orderEyes = m_orderPresents = m_orderBusy = 0;
			}
		}
		// What these eyes found before them on the queue since the eyes before.
		if (m_sinceComposite > 1) m_gateStacked++;
		if (m_sinceComposite > m_gateMost) m_gateMost = m_sinceComposite;
		m_sinceComposite = m_presentsSinceComposite = 0;
		// (Rule 2: not before the frame has ended, displayAfterFrame.)
		if (ok && m_gateOne >= 2 && m_gateWindow >= 0 && !gateBehind()) {
			m_gateShut = true;
		} else {
			m_gateShut = false;
			displayFlushParked(false, 0, 1);
		}
		if (ok && warmSlot >= 0) displayWarmSubmit(warmSlot);
		held = m_gateHeld;
		direct = m_gateDirect;
		forced = m_gateForced;
	}
	m_gateTaken.notify_all();
	if (changed)
		gxvkLog("display: from here on the game's frames follow the eyes %s (in %u frames of eyes the game handed over %u, and %u found its commands before them; rule 3 is held for %u counts of keeping up)",
		        changed > 0 ? "right behind them, its frames being longer than a refresh" : "after their frame's end, the game keeping up again",
		        countEyes, countPresents, countBusy, countHold);
	if (!ok) {
		if (frame.publication) frame.publication->uses--;
		frame.publication = nullptr;
		return false;
	}
	frame.busy = true;
	d.submitted++;
	if (d.submitted == 1 || d.submitted == 720 || d.submitted % 7200 == 0)
		gxvkLog("display: %u frames of eyes handed over, %u publications taken; of the game's submissions %u waited for the eyes, %u went straight on, %u were sent after waiting in vain",
		        d.submitted, d.taken, held, direct, forced);
	return true;
}

// ---------------------------------------------------------------------------
// Warm work (debug.gxvk.warm, m_warm in vk_pipeline.cpp)
// ---------------------------------------------------------------------------

// The first time warm work is wanted. Blits need no shader or pipeline; the
// images' memory comes straight from the device, as the vertex buffer's does.
bool GXVkPipeline::displayWarmCreate()
{
	Display &d = m_display;
	if (d.warmReady) return true;
	if (d.warmFailed || !d.ready) return false;
	d.warmFailed = true; // until everything below exists
	for (WarmSlot &slot : d.warm) {
		VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		alloc.commandPool = d.pool;
		alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		alloc.commandBufferCount = 1;
		VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (!gxvkOk(vkAllocateCommandBuffers(m_device, &alloc, &slot.cmd), "warm command buffer") ||
		    !gxvkOk(vkCreateFence(m_device, &fence, nullptr, &slot.fence), "warm fence")) {
			gxvkLog("display: no warm work");
			return false;
		}
	}
	if (m_warmTimed) {
		VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
		queries.queryCount = 2 * kWarmSlots;
		if (!gxvkOk(vkCreateQueryPool(m_device, &queries, nullptr, &d.warmQueries), "warm query pool")) {
			gxvkLog("display: no warm work");
			return false;
		}
	}
	const auto image = [&](VkImage &made, VkDeviceMemory &memory, uint32_t size, VkImageUsageFlags usage) {
		VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		info.imageType = VK_IMAGE_TYPE_2D;
		info.format = VK_FORMAT_R8G8B8A8_UNORM;
		info.extent = {size, size, 1};
		info.mipLevels = info.arrayLayers = 1;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.tiling = VK_IMAGE_TILING_OPTIMAL;
		info.usage = usage;
		if (!gxvkOk(vkCreateImage(m_device, &info, nullptr, &made), "warm image")) return false;
		VkMemoryRequirements need{};
		vkGetImageMemoryRequirements(m_device, made, &need);
		VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		allocate.allocationSize = need.size;
		uint32_t type = 0;
		return findMemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type) && (allocate.memoryTypeIndex = type, true) &&
		       gxvkOk(vkAllocateMemory(m_device, &allocate, nullptr, &memory), "warm image memory") &&
		       gxvkOk(vkBindImageMemory(m_device, made, memory, 0), "warm image bind");
	};
	if (!image(d.warmFrom, d.warmFromMemory, 512, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
	    !image(d.warmTo, d.warmToMemory, 1024, VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
		gxvkLog("display: no warm work");
		return false;
	}
	d.warmBlits = m_warmFixed ? m_warmFixed : 4;
	d.warmFailed = false;
	d.warmReady = true;
	return true;
}

// Warm work for this frame of eyes, recorded if it may be wanted (the gate
// decides, displayWarmSubmit): the slot it is in, or -1. None while the warm
// work handed over last is still with the GPU in every slot.
int GXVkPipeline::displayWarmRecord()
{
	Display &d = m_display;
	if (m_warmEyes.load() + 1 < (unsigned)m_warmAfter || m_warmRun.load() >= (unsigned)m_warmMost || !displayWarmCreate()) return -1;
	int index = -1;
	for (int i = 0; i < kWarmSlots && index < 0; i++) {
		if (!d.warm[i].busy) index = i;
	}
	if (index < 0) {
		d.warmSkipped++;
		return -1;
	}
	WarmSlot &slot = d.warm[index];
	const VkCommandBuffer cmd = slot.cmd;
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!gxvkOk(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer(warm)")) return -1;
	if (m_warmTimed) {
		vkCmdResetQueryPool(cmd, d.warmQueries, 2 * (uint32_t)index, 2);
		// Once everything before it on the queue has finished: the eyes' time
		// is not counted as the warm work's.
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d.warmQueries, 2 * (uint32_t)index);
	}
	const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if (!d.warmCleared) {
		VkImageMemoryBarrier barriers[2]{};
		for (VkImageMemoryBarrier &barrier : barriers) {
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.subresourceRange = whole;
		}
		barriers[0].image = d.warmFrom;
		barriers[1].image = d.warmTo;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
		const VkClearColorValue grey{{0.5f, 0.5f, 0.5f, 1.0f}};
		vkCmdClearColorImage(cmd, d.warmFrom, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &whole);
		barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, barriers);
	}
	VkImageBlit region{};
	region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.srcOffsets[1] = {512, 512, 1};
	region.dstOffsets[1] = {1024, 1024, 1};
	VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	after.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	for (int i = 0; i < d.warmBlits; i++) {
		// Each blit writes over the one before it, the warm work before included.
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &after, 0, nullptr, 0, nullptr);
		vkCmdBlitImage(cmd, d.warmFrom, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.warmTo, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
		               VK_FILTER_LINEAR);
	}
	if (m_warmTimed) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d.warmQueries, 2 * (uint32_t)index + 1);
	if (!gxvkOk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer(warm)")) return -1;
	slot.blits = d.warmBlits;
	return index;
}

// m_gate held, after the eyes and what went on behind them: the warm work
// recorded for them goes onto the queue if the game has handed nothing over
// for long enough, and has nothing waiting and nothing left on the GPU.
bool GXVkPipeline::displayWarmSubmit(int index)
{
	Display &d = m_display;
	const unsigned eyes = m_warmEyes.load();
	if (eyes < (unsigned)m_warmAfter || m_warmRun.load() >= (unsigned)m_warmMost || !m_parked.empty() || !displayGpuIdle(1)) return false;
	WarmSlot &slot = d.warm[index];
	VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
	info.commandBufferCount = 1;
	info.pCommandBuffers = &slot.cmd;
	if (!gxvkOk(vkQueueSubmit(m_queue, 1, &info, slot.fence), "vkQueueSubmit(warm)")) return false;
	m_warmRun.fetch_add(1);
	m_warmFence = slot.fence;
	slot.busy = true;
	d.warmCleared = true;
	d.warmSent++;
	d.warmLastBlits = slot.blits;
	trace(GXVK_TRACE_WARM, 1, slot.blits, d.warmLast, eyes);
	return true;
}

// Warm work the GPU has finished: how long it took, and from that how many
// blits the next gets (gxvkWarmStep).
void GXVkPipeline::displayWarmMeasured(WarmSlot &slot, int index)
{
	Display &d = m_display;
	if (!m_warmTimed) return;
	uint64_t stamps[2] = {};
	if (vkGetQueryPoolResults(m_device, d.warmQueries, 2 * (uint32_t)index, 2, sizeof(stamps), stamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) !=
	    VK_SUCCESS)
		return;
	const uint64_t ticks = (stamps[1] - stamps[0]) & m_warmTickMask;
	const int64_t micros = (int64_t)((double)ticks * m_warmTickNs / 1000.0 + 0.5);
	d.warmLast = micros;
	d.warmMicros += (uint64_t)micros;
	if (m_warmFixed) return;
	d.warmBlits = gxvkWarmStep(slot.blits, m_warm, micros);
}

// Before the display thread stops drawing for a while (the session ends, or
// its swapchains go): everything it handed over is waited for and everything
// it held is given back.
void GXVkPipeline::displayRest()
{
	Display &d = m_display;
	if (d.open) displaySubmit();
	displayIdle(); // no frame's end will come for what waits
	displayCollect(true);
	{
		// The count running is dropped: its time would take in the rest. The
		// next frame of eyes begins a new one (displaySubmit).
		std::lock_guard<std::mutex> hold(m_gate);
		m_orderSince = 0;
		m_orderEyes = m_orderPresents = m_orderBusy = 0;
	}
	if (d.submitted != d.reported) {
		unsigned held = 0, direct = 0, forced = 0;
		{
			std::lock_guard<std::mutex> hold(m_gate);
			held = m_gateHeld;
			direct = m_gateDirect;
			forced = m_gateForced;
		}
		gxvkLog("display: at rest after %u frames of eyes, %u publications taken; of the game's submissions %u waited for the eyes, %u went straight on, %u were sent after waiting in vain",
		        d.submitted, d.taken, held, direct, forced);
		d.reported = d.submitted;
	}
	// A frame the GPU did not finish in five seconds still draws from its
	// publication: that one stays here (displayCollect gives it back if the
	// frame ever ends); the rest go back.
	std::lock_guard<std::mutex> hold(m_published);
	if (d.current) d.retiring.push_back(d.current);
	d.current = nullptr;
	for (size_t i = 0; i < d.retiring.size();) {
		if (d.retiring[i]->uses > 0) {
			i++;
			continue;
		}
		m_pubReturned.push_back(d.retiring[i]);
		d.retiring.erase(d.retiring.begin() + (ptrdiff_t)i);
	}
	if (!d.retiring.empty()) gxvkLog("display: %d publications are still drawn from by frames the GPU has not finished", (int)d.retiring.size());
}

// A refresh in which the display thread put no eyes on the queue (the room
// alone is shown, or nothing): what waits for its eyes goes on regardless.
void GXVkPipeline::displayIdle()
{
	{
		std::lock_guard<std::mutex> hold(m_gate);
		m_gateShut = false;
		if (m_parked.empty()) return;
		displayFlushParked(true, 3, 1); // (the game's thread too, from displayForgetImages: traced as the display thread's)
	}
	m_gateTaken.notify_all();
}

void GXVkPipeline::displayForgetImages()
{
	Display &d = m_display;
	displayRest();
	for (const DisplayFrame &frame : d.frames) {
		if (!frame.busy) continue;
		// Its commands name these views: they are left to the device's end.
		gxvkLog("display: a frame is still on the GPU; the views of the runtime's images are kept");
		d.eyes.clear();
		return;
	}
	for (auto &entry : d.eyes) {
		if (entry.second.view) vkDestroyImageView(m_device, entry.second.view, nullptr);
	}
	d.eyes.clear();
}

// ---------------------------------------------------------------------------
// The trace (debug.gxvk.trace, m_trace)
// ---------------------------------------------------------------------------

// Any thread. The record's place is taken first and filled after: a dump made
// at that moment may find it half written (it is a diagnostic; the dump goes
// by time, and the ring has room for minutes).
int64_t GXVkPipeline::traceWrite(uint32_t kind, uint32_t thread, int64_t a, int64_t b, int64_t c)
{
	const int64_t ns = gxvkNanos();
	TraceRecord &record = m_trace[m_traceNext.fetch_add(1, std::memory_order_relaxed) & (kTraceRecords - 1)];
	record.ns = ns;
	record.kind = kind;
	record.thread = thread;
	record.a = a;
	record.b = b;
	record.c = c;
	return ns;
}

// The display thread, right after the runtime's wake-up: whether the eyes it
// handed over last have come off the GPU by now (EYES_DONE). Their frame is
// the last one begun (d.frame); its fence is only looked at, never waited for.
// A frame no longer busy is known to be finished (displayCollect or
// displayWaitEyes found it so). Nothing is traced if no eyes went on since
// the last call.
void GXVkPipeline::traceEyesDone(int64_t waitedMicros)
{
	Display &d = m_display;
	if (!m_trace || !m_traceEyesSent || d.open || d.frame < 0) return;
	const DisplayFrame &frame = d.frames[d.frame];
	const bool done = !frame.busy || vkGetFenceStatus(m_device, frame.fence) == VK_SUCCESS;
	trace(GXVK_TRACE_EYES_DONE, 1, done ? 1 : 0, m_traceEyesSent, waitedMicros);
	m_traceEyesSent = 0;
}

// Any thread: the ring as it is, oldest first, as text. It is copied first and
// written after, with no lock of the queue's held. Records go by time: two
// threads may take their places in one order and their times in the other.
int GXVkPipeline::traceDump(const char *path)
{
	if (!m_trace || !path || !*path) return 0;
	const uint64_t next = m_traceNext.load();
	const uint64_t count = next < kTraceRecords ? next : kTraceRecords;
	std::vector<TraceRecord> records;
	records.reserve((size_t)count);
	for (uint64_t i = next - count; i < next; i++) {
		const TraceRecord &record = m_trace[i & (kTraceRecords - 1)];
		if (record.ns) records.push_back(record);
	}
	std::stable_sort(records.begin(), records.end(), [](const TraceRecord &x, const TraceRecord &y) { return x.ns < y.ns; });
	// Written under another name first: whoever fetches it never sees half a file.
	const std::string whole = path, partial = whole + ".part";
	FILE *file = fopen(partial.c_str(), "wb");
	if (!file) {
		gxvkLog("trace: cannot write %s", partial.c_str());
		return 0;
	}
	fputs("# gxvk trace v1\n", file);
	fputs("# 1=WAKE 2=BEGUN 3=EYES_SENT 4=END 5=EYES_DONE 6=PRESENT_IN 7=PRESENT_ON 8=GAME_DONE 9=PUBLISH 10=ORDER 11=WIDE "
	      "12=BOUNDARY 13=DROPS 14=BENCH 15=WARM 16=CLOCK; thread 0=game 1=display 2=other; ns: steady clock\n",
	      file);
	for (const TraceRecord &r : records)
		fprintf(file, "%lld,%u,%u,%lld,%lld,%lld\n", (long long)r.ns, r.kind, r.thread, (long long)r.a, (long long)r.b, (long long)r.c);
	const bool ok = fclose(file) == 0;
	remove(whole.c_str());
	if (!ok || rename(partial.c_str(), whole.c_str()) != 0) {
		gxvkLog("trace: cannot write %s", whole.c_str());
		return 0;
	}
	return (int)records.size();
}

extern "C" int gxvk_TraceOn(void)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->traceOn() ? 1 : 0;
}
extern "C" void gxvk_Trace(unsigned kind, long long a, long long b, long long c)
{
	GXVkPipeline *host = gxvkHost();
	if (host) host->trace(kind & 0xFFFFu, kind >> 16 > 2 ? 2u : kind >> 16, a, b, c);
}
extern "C" void gxvk_TraceEyesDone(long long waitedMicros)
{
	if (GXVkPipeline *host = gxvkHost()) host->traceEyesDone(waitedMicros);
}
extern "C" int gxvk_TraceDump(const char *path)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->traceDump(path) : 0;
}

// ---- C entry points (gxvk_host.h) ------------------------------------------

extern "C" int gxvk_DisplayMode(void)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->displayMode() : 0;
}
extern "C" void gxvk_Publish(void *payload, void (*release)(void *payload))
{
	GXVkPipeline *host = gxvkHost();
	if (host) host->displayPublish(payload, release);
	else if (release) release(payload);
}
extern "C" void *gxvk_DisplayAcquire(unsigned *serial)
{
	if (serial) *serial = 0;
	GXVkPipeline *host = gxvkHost();
	return host ? host->displayAcquire(serial) : nullptr;
}
extern "C" bool gxvk_DisplayBegin(void)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->displayBegin();
}
extern "C" bool gxvk_DisplayBeginEye(void *image, int format, int width, int height, const float *clearRGBA)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->displayBeginEye((VkImage)image, (VkFormat)format, width, height, clearRGBA);
}
extern "C" void gxvk_DisplayDraw(const GXVkHostDraw *draw)
{
	GXVkPipeline *host = gxvkHost();
	if (host && draw) host->displayDraw(*draw);
}
extern "C" void gxvk_DisplayClearDepth(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayClearDepth();
}
extern "C" void gxvk_DisplayEndEye(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayEndEye();
}
extern "C" bool gxvk_DisplaySubmit(void)
{
	GXVkPipeline *host = gxvkHost();
	return host && host->displaySubmit();
}
extern "C" void gxvk_DisplayRest(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayRest();
}
// The eyes handed over last: waits (so long at most) for them to come off the
// GPU. Microseconds from handing over to then; -1 if they are still there, -2
// if there are none to wait for.
int GXVkPipeline::displayWaitEyes(int microseconds)
{
	Display &d = m_display;
	if (d.open || d.frame < 0 || !d.frames[d.frame].busy) return -2;
	DisplayFrame &frame = d.frames[d.frame];
	if (vkWaitForFences(m_device, 1, &frame.fence, VK_TRUE, (uint64_t)(microseconds > 0 ? microseconds : 0) * 1000ull) != VK_SUCCESS) return -1;
	const int64_t took = gxvkNanos() - frame.submitted;
	vkResetFences(m_device, 1, &frame.fence);
	frame.busy = false;
	if (frame.publication) frame.publication->uses--;
	frame.publication = nullptr;
	return (int)(took / 1000);
}

// The display thread, with its frame ended and nothing to do until the next
// wake-up (gateone 2). The runtime has the frame now, so what the game's
// thread left waiting may follow the eyes onto the queue; and while the
// window after the eyes is open the thread watches for the GPU to finish the
// game's commands, and puts a Present that waits on the queue at that moment.
void GXVkPipeline::displayAfterFrame()
{
	if (m_gateOne < 2 || m_gateWindow < 0) return;
	for (;;) {
		bool sent = false, open = false;
		{
			std::lock_guard<std::mutex> hold(m_gate);
			const bool ended = m_gateShut; // the first look after a frame's end
			m_gateShut = false;
			open = gxvkNanos() - m_lastComposite <= gateWindow();
			if (!m_parked.empty() && (ended || open)) {
				const size_t before = m_parked.size();
				displayFlushParked(false, 1, 1);
				sent = m_parked.size() != before;
			}
		}
		if (sent) m_gateTaken.notify_all();
		if (!open) return;
		std::this_thread::sleep_for(std::chrono::microseconds(250));
	}
}

// (Tried and taken out again, build 39: while rule 3 holds, handing in a
// frame's end no sooner than 11 ms after the wake-up, so that the runtime
// would see no short frames while the game stalls for a tenth of a second,
// which is where most of the heavy match's remaining drops are. The runtime
// dropped 24 frames in 30 s with it, twice, against 5 to 12 without.)

// For the display thread's report: Presents that waited for the eyes, that
// went straight on, submissions sent after waiting in vain, other submissions
// (never held), eyes that found more than one submission before them, and
// the most they found since the last call. Then the rule of the queue that
// holds now (debug.gxvk.gateone; under rule 4 the one it has taken, 2 or 3),
// eyes that found commands of the game's unfinished before them, how often
// rule 4 has changed its choice, for how many counts of keeping up it holds
// rule 3 now, how many of the game's pictures went back untaken for want of
// room (displayPublish), whether the wide window after the eyes holds now
// (rule 3 and debug.gxvk.gatewide, as decided: gateWideNow), and how many
// whole milliseconds the game's thread has been blocked on the GPU's fences
// since the start (m_gpuWait, finish; a wait still running only up to the
// last count's end). Then the warm work's: how often
// it went onto the queue, how many microseconds of it were measured on the
// GPU (both since the start), and how many blits the last one had (the
// display thread's own counts: it is the only caller); and how many of the
// game's Presents waited for warm work to finish, since the start.
// Seventeen counts.
void GXVkPipeline::displayGateStats(unsigned *out)
{
	out[13] = m_display.warmSent;
	out[14] = (unsigned)m_display.warmMicros;
	out[15] = (unsigned)m_display.warmLastBlits;
	{
		std::lock_guard<std::mutex> hold(m_published);
		out[10] = m_pubDropped;
	}
	std::lock_guard<std::mutex> hold(m_gate);
	out[11] = gateWideNow() ? 1 : 0;
	{
		// With what the count running now has not taken yet.
		std::lock_guard<std::mutex> waits(m_gpuWaitLock);
		out[12] = (unsigned)((m_gpuWaitAllNs + m_gpuWait.waited) / 1000000);
	}
	out[6] = m_gateOne < 2 ? (unsigned)(m_gateOne > 0 ? 1 : 0) : gateBehind() ? 3u : 2u;
	out[7] = m_orderBusyAll;
	out[8] = m_orderChanges;
	out[9] = m_gateOne >= 4 ? m_order.hold : 0;
	out[0] = m_gateHeld;
	out[1] = m_gateDirect;
	out[2] = m_gateForced;
	out[3] = m_gateOther;
	out[4] = m_gateStacked;
	out[5] = m_gateMost;
	out[16] = m_warmWaited;
	m_gateMost = 0;
}

extern "C" int gxvk_DisplayWaitEyes(int microseconds)
{
	GXVkPipeline *host = gxvkHost();
	return host ? host->displayWaitEyes(microseconds) : -2;
}
extern "C" void gxvk_DisplayAfterFrame(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayAfterFrame();
}
extern "C" void gxvk_DisplayGateStats(unsigned *out)
{
	for (int i = 0; i < 17; i++) out[i] = 0;
	if (GXVkPipeline *host = gxvkHost()) host->displayGateStats(out);
}
// The rig: the warm work's counts. wait: everything the display thread
// handed over is waited for first, so that each counts as finished.
void GXVkPipeline::displayWarmTest(unsigned *out, bool wait)
{
	Display &d = m_display;
	if (wait) displayCollect(true);
	out[0] = d.warmSent;
	out[1] = (unsigned)d.warmMicros;
	out[2] = (unsigned)d.warmLastBlits;
	out[3] = m_warmEyes.load();
	out[4] = m_warmRun.load();
	out[5] = d.warmSkipped;
	out[6] = (unsigned)m_warm;
	out[7] = d.warmReady ? 1 : 0;
	{
		std::lock_guard<std::mutex> hold(m_gate);
		out[9] = m_warmWaited;
	}
	out[8] = (unsigned)d.warmBlits;
}
extern "C" void gxvk_TestWarm(unsigned *out, int wait)
{
	for (int i = 0; i < 10; i++) out[i] = 0;
	if (GXVkPipeline *host = gxvkHost()) host->displayWarmTest(out, wait != 0);
}
extern "C" void gxvk_TestWarmBusy(int busy)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayWarmTestBusy(busy != 0);
}
extern "C" int gxvk_TestWarmStep(int blits, int target, long long micros)
{
	return gxvkWarmStep(blits, target, (int64_t)micros);
}
extern "C" int gxvk_TestOrderChoice(int isLong, unsigned eyes, unsigned presents, unsigned busy, unsigned *state)
{
	GXVkOrder order{state[0], state[1], state[2]};
	const bool taken = gxvkOrderChoice(isLong != 0, eyes, presents, busy, order);
	state[0] = order.calm;
	state[1] = order.hold;
	state[2] = order.quiet;
	return taken ? 1 : 0;
}
extern "C" int gxvk_TestWindowChoice(long long elapsedMicros, long long waitedMicros)
{
	// Microseconds to nanoseconds, held where that cannot overflow.
	const auto nanos = [](long long micros) {
		const int64_t most = INT64_MAX / 1000;
		return (int64_t)std::max<long long>(-most, std::min<long long>(most, micros)) * 1000;
	};
	return gxvkWindowChoice(nanos(elapsedMicros), nanos(waitedMicros)) ? 1 : 0;
}
extern "C" int gxvk_TestWaitClock(const long long *steps, int count, long long *taken)
{
	GXVkWaitClock clock;
	int takes = 0;
	for (int i = 0; i < count; i++) {
		const int64_t now = (int64_t)steps[2 * i + 1] * 1000;
		if (steps[2 * i] == 0) clock.begin(now);
		else if (steps[2 * i] == 1) clock.end(now);
		else taken[takes++] = (long long)(clock.take(now) / 1000);
	}
	return takes;
}
extern "C" void gxvk_DisplayIdle(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayIdle();
}
extern "C" void gxvk_DisplayForgetImages(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->displayForgetImages();
}
extern "C" void gxvk_QueueLock(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->queueLock();
}
extern "C" void gxvk_QueueUnlock(void)
{
	if (GXVkPipeline *host = gxvkHost()) host->queueUnlock();
}
extern "C" bool gxvk_DisplayReadEye(void *image, unsigned char *rgba, int capacityBytes, int *width, int *height)
{
	GXVkPipeline *host = gxvkHost();
	std::vector<uint8_t> pixels;
	int w = 0, h = 0;
	if (!host || !host->displayReadEye((VkImage)image, pixels, w, h)) return false;
	if (width) *width = w;
	if (height) *height = h;
	if (!rgba || (size_t)capacityBytes < pixels.size()) return false;
	memcpy(rgba, pixels.data(), pixels.size());
	return true;
}
