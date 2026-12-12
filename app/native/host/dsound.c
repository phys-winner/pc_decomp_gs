/* DirectSound no longer has a COM front end.
 * Guest-visible sound objects are poison cells. Hooked sites call the native
 * sound API in grief_audio.c. This translation unit is intentionally empty so
 * the host glob does not define a second copy of those symbols. */
typedef int grief_dsound_retired;
