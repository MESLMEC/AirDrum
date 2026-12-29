# airdrum base

this is the station side of airdrum.

the stick detects a hit and sends one byte through esp-now. this project receives that byte, chooses the matching drum sound, mixes active sounds, and sends the result to a pcm5102a dac through i2s.

the important goal is that a hit should reach the speaker quickly. that is why the code keeps the receive path short, keeps audio ready all the time, and avoids waiting in places where a new hit may arrive.

## hit ids

the first byte of an esp-now message is the sound id:

```text
0 = hat
1 = snare
2 = kick
3 = crash
```

ids above 3 are ignored.

the station does not check the sender mac address and does not register an esp-now peer. it accepts valid ids from any sender on channel 1. the sender already decides when a stick hit is real, so this side does not add another debounce delay.

the receiver reads rssi and logs it. rssi is useful for seeing radio strength, but it does not take part in sound generation.

## how a hit moves through the program

```text
esp-now receive callback
            |
            v
       hit_queue
            |
            v
        hit_task
            |
            v
        sounds[]
            |
            v
     speaker_task
            |
            v
           i2s
```

the esp-now callback validates the packet, reads the id, and puts that id into `hit_queue`. it does not decode a sound and it does not write to i2s. this matters because the callback runs in the wifi task. making it do audio work would keep the wifi task busy and could delay later hits.

the queue send uses zero wait time. if the queue is full, the callback drops the new hit instead of waiting. waiting in the wifi task would add latency to every hit behind the full queue.

`hit_task` waits for ids from the queue. after receiving an id, it resets that voice position to zero and marks it active. hitting the same id again restarts that sound. hitting another id starts another voice, so sounds can overlap.

`speaker_task` continuously creates audio buffers and writes them to i2s. it also writes silence when no voice is active. keeping i2s running means a new hit does not first need to start an audio stream or wait for a setup step.

## why the sounds are `.h` files

the drum recordings are converted ahead of time into raw pcm byte arrays:

```text
hat.h
snare.h
kick.h
crash.h
```

the files contain the sound data directly in the program image. the code does not open a wav file, search a filesystem, parse a wav header, or decode compressed audio after a hit arrives.

that choice matters for latency:

- sample data is already available in memory when the program runs
- a hit does not wait for filesystem access
- there is no wav parsing on the hit path
- there is no runtime codec or resampling work
- playback can start by reading the next two pcm bytes immediately

the cost is flash space. the four sample arrays together are about 2.1 mb, so the project needs the 4 mb flash and large app partition described below. this trades storage for a simpler and faster playback path.

each sample is:

- mono
- signed 16 bit
- little endian
- two bytes per sample

the `sounds` table maps each id to its sample pointer and byte length. it also keeps the playback state for that voice:

- `active` says whether the voice is playing
- `pos` is the byte position of the next sample
- `seq` counts restarts of that voice

there is one voice for each id. different ids can play at the same time. a repeated id resets only its own voice.

## esp-now setup

the station starts wifi in station mode, disables modem power saving, sets channel 1, initializes esp-now, creates the hit queue, and registers the receive callback.

power saving is disabled with `esp_wifi_set_ps(WIFI_PS_NONE)`. modem sleep can save power, but it can also add wakeup delay. this project gives response time priority over that power saving.

the queue is created before the receive callback is registered. once the callback is registered, a packet can arrive at any time. the queue must already exist before that can happen.

the queue has eight slots and each slot stores one `uint8_t` id:

```c
xQueueCreate(8, sizeof(uint8_t))
```

eight hits can wait for `hit_task`. the ninth hit is dropped if the first eight have not been taken yet. this is a deliberate bounded queue. it prevents an endless hit burst from using unlimited memory and keeps the receive callback non blocking.

## i2s output

the station uses i2s channel 0 as master output for a pcm5102a dac.

```text
bck  = gpio 26
ws   = gpio 25
dout = gpio 22
mclk = unused
```

the pcm5102a sck pin is tied to ground. the configured format is:

- philips i2s
- 44100 hz
- 16 bit
- stereo

the source sounds are mono. each source sample is copied to both output channels, so one mono sample becomes one stereo frame:

```text
left sample + right sample
```

## buffer size and dma

`AUDIO_FRAMES` is 64. one buffer contains:

```text
64 frames * 2 channels * 2 bytes = 256 bytes
```

at 44100 hz, 64 frames are about 1.45 ms of audio. this keeps the amount of audio waiting in one buffer small, which helps hit response time. a smaller value could reduce that amount further, but the task would need to prepare the next buffer more often and would have less time to do it before the speaker runs out of audio. a larger value gives the task more time to prepare the next buffer, but adds more audio delay.

the i2s channel uses four dma descriptors. four descriptors of 64 frames hold about 5.8 ms of audio. one small buffer keeps latency low, while several descriptors give the hardware enough queued data to keep playing if the task is briefly busy.

these are code settings, so they can be tuned later:

- lower `AUDIO_FRAMES` for less buffering, but the task must prepare buffers more often
- raise `AUDIO_FRAMES` for more time to prepare each buffer, but also more delay
- lower `dma_desc_num` for less total audio waiting, but less protection against a busy task
- raise `dma_desc_num` for more protection against a busy task, but more total audio waiting

## why the work is split into tasks

the receive callback, hit handling, and speaker output have different timing needs, so they are not put into one function.

`hit_task` waits on the queue and changes which voices are active. it does not generate the audio buffer and it does not wait for i2s.

`speaker_task` keeps the audio stream supplied. it mixes the current voices and writes a buffer to i2s. the i2s write can wait for dma space, so putting that wait in the receive callback would be a problem.

the tasks are pinned to core 1. `hit_task` has priority 10 and `speaker_task` has priority 15. the speaker has higher priority because missing an audio refill can cause a gap or crackle. hit bookkeeping is still separate and the queue keeps incoming ids until `hit_task` handles them.

## mixing voices

for every output frame, `speaker_task` checks all four voices. for each active voice it:

1. reads two source bytes
2. combines them into one signed 16 bit sample
3. scales that sample with `MIX_GAIN`
4. adds it to the frame accumulator
5. moves that voice position forward by two bytes

the accumulator is 32 bit while voices are being added. after all active voices are included, it is clamped to the signed 16 bit range before being put into the output buffer. without clamping, a loud overlap could wrap around and become a wrong negative or positive value.

`MIX_GAIN` is 230. the mixer uses 256 as full volume, so every voice is scaled to about 90 percent before voices are added. this gives overlapping sounds some headroom. the gain is applied to each voice before the sum, not once after the voices have already been added.

## why the speaker copies voice state

`hit_task` and `speaker_task` share the voice state, so they use `sounds_mux` to protect it.

the speaker locks briefly, copies all four voice records into a local `voices` array, and unlocks. it then decodes samples, mixes frames, and builds the output buffer from that local copy. it does not hold the lock while doing that work or while waiting in `i2s_channel_write`.

keeping the lock away from i2s is important. an i2s write can wait for dma space. if the speaker held the lock during that wait, `hit_task` could not restart a voice quickly.

after building the buffer, the speaker locks again to save the updated positions. it only saves a voice when its saved `seq` still matches the shared `seq`.

if a new hit restarts a voice while the speaker is mixing, `hit_task` resets that voice and increments `seq`. the speaker then sees the sequence changed and skips its old position write-back. that keeps the new restart from being overwritten by stale progress from the old local copy.

## startup order

`app_main` initializes nvs first. if nvs needs an erase because it has no free pages or a new format, it erases and initializes it again.

then it starts wifi and esp-now, initializes i2s, creates `hit_task`, and creates `speaker_task`.

the queue exists before esp-now starts receiving. i2s exists before `speaker_task` starts writing. these orders make sure each task has the resources it needs before it can run.

## build configuration

the project targets an esp32 dev kit with 4 mb flash.

the default configuration selects:

- 4 mb flash
- one large factory app partition
- partition table offset `0x9000`

the normal single app partition is 1 mb. the embedded drum arrays make this application larger than that, so the large factory partition is required.

to configure and build:

```sh
idf.py menuconfig
idf.py build
idf.py flash monitor
```

most users only need `menuconfig` when changing project settings. the project already includes the saved defaults needed for the 4 mb flash and large app partition.

when we maintain the project and intentionally change a menuconfig setting, we save the reusable defaults with:

```sh
idf.py save-defconfig
```

the component directly requires i2s, wifi, event, netif, and nvs flash support in `main/CMakeLists.txt`.
