# Alligator
Stereo filter / envelope follower / LFO / VCA plugin modelled on the functions of the Mutronics Mutator.
Also: host tempo sync, stereo width, dry/wet mix and output volume. All are automatable.

## Build (needs CMake, Git and Visual Studio 2022 or Xcode)
    cmake -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --config Release
Copy build/Alligator_artefacts/Release/VST3/Alligator.vst3 to
C:\Program Files\Common Files\VST3 (Windows) or ~/Library/Audio/Plug-Ins/VST3 (macOS).

No compiler? Push this folder to a GitHub repository; the included Actions workflow builds Windows and macOS downloads.

## Use
- External source: route a sidechain to the plugin and set Env Source to External.
- MIDI: route a MIDI track to the plugin. Channel 2 listens on the chosen channel + 1.
  Gate mode: notes open the gate. Envelope mode: a note restarts and holds the LFO until release.
  Note number shifts cutoff (C4 = knob setting), pitch bend sweeps, CC1 adds resonance, CC7 sets volume.
- The hardware CV input is replaced by automating Cutoff.
- The sound is an approximation, not a circuit-level model. No oversampling.

JUCE has its own licence terms; check them before distributing.
