# AFR frame buffering

The experimental launcher checkbox beside Sync FPS enables a bounded AFR queue. It defaults
to off, is saved as `frameBuffering`, and takes effect while Sync FPS is enabled
and the game is driving in full or half AFR. Mono uses its existing policy.

Enabled behavior:

- Prime one extra display interval of game-render credits on entry.
- Retain unused credits, capped at four in full AFR or two in half AFR.
- Consume stereo transport in frame order, stopping after one complete-pair
  promotion in full AFR or one cache update in half AFR per display iteration.
- Leave subsequent frames in the existing four-slot transport for the next
  presentation. GPU completion and consumer acknowledgement still protect slots.
- Continue reprojecting the retained source images using their recorded metadata.

The intent is to absorb short production timing variations, at the cost of older images
(roughly one display interval when the extra queue is filled). It cannot maintain
full-rate output when rendering remains below twice the headset refresh rate,
and it does not correct an incorrect source pose or temporal reconstruction.
Switching it off restores the existing latest-update/drained-token behavior.

Restart the game and host through the rebuilt launcher before first use: the
four-credit semaphore uses a new name shared by the proxy and host. Subsequent
checkbox changes apply live. Compare the same turn with buffering off/on and
keep other settings fixed. A repeatable smoothness benefit has not yet been
established; leave it off for normal use.

## Why AFR only

AFR copies each source into a private eye cache and assembles stereo updates.
This option preserves the order of those updates and allows additional render
credits. Mono directly samples the latest shared texture and keeps that slot
pinned until its final draw completes. Buffering mono would require a separate
selection/ownership policy, with no demonstrated benefit from these sessions.

## Incremental acknowledgements

The host tracks the completion fence for each copied frame in a bounded pending
queue. It acknowledges the completed prefix without waiting for newer copies.
Completion is checked during transport consumption, before releasing game-frame
credits, and after OpenXR submission. These checks do not wait for the GPU;
unfinished sources remain protected. Source reconfiguration clears the pending
queue after the existing GPU drain, and device removal does not count as a
successful fence completion. The fix applies independently of buffering.

Temporary transport timing workers and CSV capture are not part of this change.
The existing normal capture-pause and stereo-reuse logs remain available.
