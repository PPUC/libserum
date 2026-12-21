#pragma once

#ifdef _MSC_VER
#define SERUM_API extern "C" __declspec(dllexport)
#else
#define SERUM_API extern "C" __attribute__((visibility("default")))
#endif

#include "serum.h"

/** @brief Set the log callback
 *
 *  Set the log callback.
 *
 *  @param callback
 *  @param userData
 */
SERUM_API void Serum_SetLogCallback(Serum_LogCallback callback,
                                    const void* userData);

/** @brief Load a Serum colorization
 *
 * Loads <altcolorpath>/<romname>/<romname>.cROMc, the file the colorization's
 * author exports, with the scenes and scaling settings it carries. A .cROM or
 * .cRZ is not loaded; the log names one that is there. No pup.csv or
 * scaling.txt beside it is read, and nothing is written.
 *
 *  @param altcolorpath: path to the altcolor directory (e.g. "C:\\visual
 * pinball\\vpinmame\\altcolor\\")
 *  @param romname: name of the rom (e.g. "afm_113b")
 *  @param flags (only needed for v2 files): this can be a combination of:
 * FLAG_REQUEST_32P_FRAMES (if you want the 32-pixel-high frame to be returned
 * if available) / FLAG_REQUEST_64P_FRAMES (same for 64-pixel-high frame) /
 * FLAG_REQUEST_FILL_MODIFIED_ELEMENTS (Serum_Rotate() fills the
 * modifiedelementsXX buffers to know which points have changed in the rotation)
 *
 *  @return A pointer to the Serum_Frame_Struc as described in the serum.h file
 * (to keep and read all along the use of the loaded Serum)
 */
SERUM_API Serum_Frame_Struc* Serum_Load(const char* const altcolorpath,
                                        const char* const romname,
                                        uint8_t flags);

/** @brief Load a colorization an authoring tool hands over
 *
 * libserum asks for every element of every block through source->fill(), in
 * the order of the blocks, and builds the colorization. No file is read or
 * written apart from the pup.csv: no cROMc, no scaling.txt. A colorization
 * loaded before is released first, also when the call fails.
 *
 * @param source: the header values, fill() and the settings payload
 * @param csvPath: for a colorization without scenes in its settings, the
 * pup.csv to read the scenes from, parsed before the lookups are built as
 * Serum_Load() does for a pup.csv beside a cROMc; NULL for none
 * @param flags: as for Serum_Load()
 *
 * @return As Serum_Load(). NULL if the data cannot be loaded; nothing is
 * loaded then and Serum_GetLastErrorMessage() says why.
 */
SERUM_API Serum_Frame_Struc* Serum_LoadFromSource(
    const Serum_Colorization_Source* source, const char* const csvPath,
    uint8_t flags);

/** @brief Write the cROMc of a colorization an authoring tool hands over
 *
 * Builds the colorization from the source as Serum_LoadFromSource() does, but
 * with the smaller packing, and writes its cROMc to cromcPath, the file
 * Serum_Load() loads. Nothing stays loaded.
 * Scenes and scaling settings come from the source's settings payload only.
 *
 * @return false with Serum_GetLastErrorMessage() when it fails.
 */
SERUM_API bool Serum_ConcentrateFromSource(
    const Serum_Colorization_Source* source, const char* const cromcPath);

/** @brief Write the cROMc of a source, signed by its author
 *
 * As Serum_ConcentrateFromSource(), then appends the signature of the file
 * made with the author's key (see Serum_Signing_Key). key NULL writes an
 * unsigned cROMc.
 *
 * @return false with Serum_GetLastErrorMessage() when it fails, also for a
 * certificate that is not one of the key.
 */
SERUM_API bool Serum_ConcentrateFromSourceSigned(
    const Serum_Colorization_Source* source, const char* const cromcPath,
    const Serum_Signing_Key* key);

/** @brief What the signature of the colorization loaded last says
 *
 * Set by Serum_Load(): SERUM_AUTHENTICITY_UNSIGNED for a cROMc without a
 * signature, SERUM_AUTHENTICITY_SIGNED with the author's identity and name for
 * one that is unchanged since its author signed it, SERUM_AUTHENTICITY_MODIFIED
 * with the reason for one changed since, or whose signature no trusted key
 * vouches for. Such a colorization is loaded and colorized all the same, with
 * a notice on the display at the start and from time to time. A colorization
 * of Serum_LoadFromSource() is unsigned.
 *
 * @param authenticity: its size set to sizeof(Serum_Authenticity)
 * @return false for a missing or too small structure
 */
SERUM_API bool Serum_GetAuthenticity(Serum_Authenticity* authenticity);

/** @brief The colorization's text: its author, license and terms of use
 *
 * As the authoring tool wrote it into the cROMc (UTF-8, lines ending with
 * '\n'); empty when it has none. A cROMc of the current version keeps it
 * uncompressed in its header, readable without libserum. Valid until the next
 * load.
 */
SERUM_API const char* Serum_GetColorizationText(void);

/** @brief The ROM the loaded colorization was made for, as its file says.
 *
 * Whatever name the file was loaded under: a device that keeps its only
 * colorization under a generic name learns the game from it.
 *
 * @return the ROM name, "" while no colorization is loaded; valid until the
 * next load or Serum_Dispose()
 */
SERUM_API const char* Serum_GetRomName(void);

/** @brief Check the signature of a cROMc without loading it */
SERUM_API bool Serum_CheckConcentrateSignature(
    const char* const cromcPath, Serum_Authenticity* authenticity);

/** @brief The public key of a signing key's 32-byte seed */
SERUM_API bool Serum_Signing_PublicKey(const uint8_t seed[32],
                                       uint8_t publicKey[32]);

/** @brief Check an author's certificate (its text form)
 *
 * Fills authenticity with the identity and name the certificate names, and,
 * when it is not trusted, the reason (status SERUM_AUTHENTICITY_MODIFIED).
 *
 * @param publicKey: the key the certificate has to be for, or NULL
 * @return true for a certificate a trusted key vouches for
 */
SERUM_API bool Serum_Signing_CheckCertificate(const char* const certificate,
                                              const uint8_t publicKey[32],
                                              Serum_Authenticity* authenticity);

/** @brief Set timeout for skipping unknown frames
 *
 * Unknown frames are ignored until this timeout elapses and a full lookup is
 * retried.
 *
 * @param milliseconds: Timeout in milliseconds (0 disables timeout handling)
 */
SERUM_API void Serum_SetIgnoreUnknownFramesTimeout(uint16_t milliseconds);

/** @brief Set maximum number of consecutive unknown frames to skip
 *
 * @param maximum: Maximum number of unknown frames before forcing lookup
 */
SERUM_API void Serum_SetMaximumUnknownFramesToSkip(uint8_t maximum);

/** @brief Set fallback monochrome palette used by libserum
 *
 * @param palette: Pointer to palette data (RGB triplets)
 * @param bitDepth: Bit depth of source frames (typically 2 or 4)
 */
SERUM_API void Serum_SetStandardPalette(const uint8_t* palette,
                                        const int bitDepth);

/** @brief Get the upscaling algorithm selected for the loaded colorization
 *
 * Valid after a successful Serum_Load(). The value comes from the cROMc header,
 * as the colorization's editor set it.
 *
 * Callers that scale libserum's output frame further (for example to fit a
 * physical DMD) should use this so their scaling matches the scaling libserum
 * applied internally. The value is the authored choice and is reported even
 * when this particular load has no extra-resolution plane to upscale into.
 *
 * @return One of the SERUM_SCALING_* constants; SERUM_SCALING_SCALE2X (the
 * default) if nothing is loaded
 */
SERUM_API uint8_t Serum_GetScalingAlgorithm(void);

/** @brief Release the content and memory of the loaded Serum file.
 */
SERUM_API void Serum_Dispose(void);

/** @brief Colorize a frame and set the values in the Serum_Frame_Struc
 * (corresponding to the pointer returned at Serum_Load() time)
 *
 * @param Frame: a buffer to the rom uncolorized frame containing width*height
 * bytes with [0,3] or [0,15] values (according to the ROM)
 *
 * @return Either return IDENTIFY_NO_FRAME if no frame in the Serum file matches
 * or, if a frame was identified, 0 if it has no rotation or a value giving the
 * time in milliseconds before the first color rotation
 */
SERUM_API uint32_t Serum_Colorize(uint8_t* frame);

/** @brief Perform the color rotations of the current frame. For v1, it modifies
 * "palette", for v2, it modifies "frame32" and/or "frame64"
 *
 * @return The time in milliseconds before the next rotation in the low word. If
 * there was a rotation in the 32P frame, the first bit of the high word is set
 * (0x10000) and if there was a rotation in the 64P frame, the second bit of the
 * high word is set (0x20000)
 */
SERUM_API uint32_t Serum_Rotate(void);

/** @brief Disable frame colorization output
 */
SERUM_API void Serum_DisableColorization(void);

/** @brief Enable frame colorization output
 */
SERUM_API void Serum_EnableColorization(void);

/** @brief Suppress external PUP trigger reporting
 */
SERUM_API void Serum_DisablePupTriggers(void);

/** @brief Enable external PUP trigger reporting
 */
SERUM_API void Serum_EnablePupTrigers(void);

/** @brief Get runtime metadata for the last Serum colorize/rotate result
 *
 * Provides frame-level metadata for the most recently processed Serum frame.
 * This is intended for diagnostics/profiling tools.
 *
 * @param metadata: Output structure. metadata->size should be set to
 * sizeof(Serum_Runtime_Metadata); zero is also accepted for current versions.
 * @return true if metadata was filled, false on invalid arguments
 */
SERUM_API bool Serum_GetRuntimeMetadata(Serum_Runtime_Metadata* metadata);
// The speaker light effects the frames colorized since the last call start:
// bit n of the result set means effects[n] is the new effect of channel n. 0
// when nothing changed. A host sends them to the lights as they come; the
// frame rendering does not wait for them.
SERUM_API uint32_t
Serum_GetLightEffects(Serum_Light_Effect effects[SERUM_LIGHT_CHANNELS]);
// The effects the colorization gives each channel when nothing else plays
// (off for a channel without one); bit n set for every channel the
// colorization has light settings for, 0 for one without speaker lights.
SERUM_API uint32_t
Serum_GetDefaultLightEffects(Serum_Light_Effect effects[SERUM_LIGHT_CHANNELS]);
// The DOF events of the frames shown since the last call, in the order they
// came: up to `capacity` of them into `events`, returning how many. Those
// that did not fit stay for the next call. A frame emits its events when it is
// shown, not again while it stays on the display; an event with a turn-off
// value has that value emitted with the next frame shown, unless that frame
// sets the same element itself. A host passes them to libdof
// (DOF::DataReceive()) as they come; libserum keeps up to
// SERUM_DOF_EVENTS_KEPT of them and drops more until they are fetched.
SERUM_API uint32_t Serum_GetDofEvents(Serum_Dof_Event* events,
                                      uint32_t capacity);

/** @brief Get the full version of this library
 *
 * @return A string formatted "major.minor.patch"
 */
SERUM_API const char* Serum_GetVersion(void);

/** @brief Get the short version of this library
 *
 * @return A string formatted "major.minor"
 */
SERUM_API const char* Serum_GetMinorVersion(void);

/** @brief Get the last fatal runtime error message
 *
 * Returns the most recent top-level exception/fatal error captured by the DLL,
 * or the reason the last Serum_LoadFromSource() or
 * Serum_ConcentrateFromSource() call failed.
 * The returned pointer is owned by libserum and remains valid until the next
 * API call that updates the stored error state.
 *
 * @return Empty string if no fatal error has been recorded
 */
SERUM_API const char* Serum_GetLastErrorMessage(void);

/** @brief Parse a scene description file in CSV format
 *
 * @param csv_filename: Path to the CSV file containing scene descriptions
 * @return true if parsing was successful
 */
SERUM_API bool Serum_Scene_ParseCSV(const char* const csv_filename);

/** @brief Generate a dump of scene data
 *
 * @param dump_filename: Path where to save the dump
 * @param id: Scene ID to dump (-1 for all scenes)
 * @return true if dump was successful
 */
SERUM_API bool Serum_Scene_GenerateDump(const char* const dump_filename,
                                        int id);

/** @brief Get information about a scene
 *
 * @param sceneId: ID of the scene
 * @param frameCount: Receives number of frames
 * @param durationPerFrame: Receives duration per frame
 * @param interruptable: Receives if scene can be interrupted
 * @param startImmediately: Receives if scene starts immediately
 * @param repeat: Receives repeat count
 * @param sceneOptions: Receives end frame behavior
 * @return true if scene info was found
 */
SERUM_API bool Serum_Scene_GetInfo(uint16_t sceneId, uint16_t* frameCount,
                                   uint16_t* durationPerFrame,
                                   bool* interruptable, bool* startImmediately,
                                   uint8_t* repeat, uint8_t* sceneOptions);

/** @brief Generate a frame for a scene
 *
 * @param sceneId: ID of the scene
 * @param frameIndex: Index of the frame to generate
 * @param buffer: Buffer to receive the frame data
 * @param group: Group number (-1 for default)
 * @return true if frame was generated
 */
SERUM_API bool Serum_Scene_GenerateFrame(uint16_t sceneId, uint16_t frameIndex,
                                         uint8_t* buffer, int group);

/** @brief Trigger a scene by ID from outside of frame matching
 *
 * Starts the given scene immediately in the internal scene pipeline.
 * The return value follows the same convention as Serum_Rotate():
 * - low word: milliseconds until next rotation/scene step
 * - high-word scene bit: FLAG_RETURNED_V2_SCENE when a scene is active
 *
 * @param sceneId: Scene ID to trigger
 * @return Timing/flags value similar to Serum_Rotate()
 */
SERUM_API uint32_t Serum_Scene_Trigger(uint16_t sceneId);

/** @brief Set rendering depth for scenes
 *
 * @param depth: New rendering depth
 */
SERUM_API void Serum_Scene_SetDepth(uint8_t depth);

/** @brief Get current rendering depth
 *
 * @return Current rendering depth
 */
SERUM_API int Serum_Scene_GetDepth(void);

/** @brief Check if scene generator is active
 *
 * @return true if scene generator is active
 */
SERUM_API bool Serum_Scene_IsActive(void);

/** @brief Reset scene generator to initial state
 */
SERUM_API void Serum_Scene_Reset(void);
