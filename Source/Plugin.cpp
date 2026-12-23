#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

using APVTS = juce::AudioProcessorValueTreeState;
enum P { bypass, source, mode, sens, attack, release, rate, wave, depth, dest, sweep, cutoff, reso, vca, numP };
static const char* ids[] = { "bypass","source","mode","sens","attack","release","rate","wave","depth","dest","sweep","cutoff","reso","vca" };
static const char* names[] = { "Bypass","Env Source","Env Mode","Sensitivity","Attack","Release","LFO Rate","Waveform","LFO Depth","LFO Dest","Env Sweep","Cutoff","Resonance","VCA" };

static juce::StringArray choices (int p)
{
    if (p == bypass) return { "Effect", "Bypass" };
    if (p == source) return { "Internal", "External" };
    if (p == mode)   return { "Envelope", "Gate" };
    if (p == wave)   return { "Triangle", "Square", "Ramp", "Inv Ramp", "Sine", "S & H", "Random" };
    if (p == dest)   return { "VCF", "Both", "VCA" };
    if (p == vca)    return { "Out", "In" };
    return {};
}

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    for (int c = 1; c <= 2; ++c)
        for (int p = 0; p < numP; ++p)
        {
            auto id = juce::ParameterID (ids[p] + juce::String (c), 1);
            auto name = "Ch" + juce::String (c) + " " + names[p];
            if (auto ch = choices (p); ! ch.isEmpty()) { l.add (std::make_unique<juce::AudioParameterChoice> (id, name, ch, 0)); continue; }
            juce::NormalisableRange<float> r (0.0f, 1.0f); float def = 0.5f;
            auto logRange = [&] (float lo, float hi, float mid, float d) { r = { lo, hi }; r.setSkewForCentre (mid); def = d; };
            if (p == attack)  logRange (0, 2000, 100, 10);
            if (p == release) logRange (3, 5000, 300, 200);
            if (p == rate)    logRange (0.1f, 100, 3, 1);
            if (p == cutoff)  logRange (20, 18000, 800, 1000);
            if (p == sweep)   { r = { -1, 1 }; def = 0.4f; }
            if (p == depth)   def = 0;
            if (p == reso)    def = 0.3f;
            l.add (std::make_unique<juce::AudioParameterFloat> (id, name, r, def));
        }
    l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID ("link", 1), "LFO Link", false));
    l.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID ("invert", 1), "Link Invert", false));
    l.add (std::make_unique<juce::AudioParameterInt> (juce::ParameterID ("midich", 1), "MIDI Channel", 1, 16, 1));
    auto pid = [] (const char* id) { return juce::ParameterID (id, 1); };
    l.add (std::make_unique<juce::AudioParameterBool> (pid ("sync"), "Tempo Sync", false));
    l.add (std::make_unique<juce::AudioParameterChoice> (pid ("div"), "Sync Division", juce::StringArray { "1/16", "1/8", "1/4", "1/2", "1 bar", "2 bars", "4 bars" }, 2));
    l.add (std::make_unique<juce::AudioParameterFloat> (pid ("width"), "Width", juce::NormalisableRange<float> (-1.0f, 1.0f), 0.0f));
    l.add (std::make_unique<juce::AudioParameterFloat> (pid ("mix"), "Mix", juce::NormalisableRange<float> (0.0f, 1.0f), 1.0f));
    l.add (std::make_unique<juce::AudioParameterFloat> (pid ("volume"), "Volume dB", juce::NormalisableRange<float> (-24.0f, 12.0f), 0.0f));
    return l;
}

// Zero-delay-feedback 4-pole (24 dB/oct) low-pass with saturation
struct Ladder
{
    float s[4] {};
    float process (float x, float g, float k)
    {
        const float G = g / (1 + g);
        const float S = (G*G*G*s[0] + G*G*s[1] + G*s[2] + s[3]) / (1 + g);
        float y = std::tanh ((x * (1 + 0.3f * k) - k * S) / (1 + k * G*G*G*G));
        for (auto& z : s) { const float v = (y - z) * G; y = v + z; z = y + v; }
        return y;
    }
};

struct Channel
{
    Ladder filter;
    float env = 0, phase = 0, smCut = 1000, smRes = 0, smSweep = 0, smDepth = 0, smByp = 0;
    float prevPhase = 0, randA = 0, randB = 0;   // random LFO values
    int note = -1; bool held = false; float bend = 0, mod = 0, volume = 1;
    std::atomic<float> meter { 0 }, lfoLight { 0 };
};

class Alligator : public juce::AudioProcessor
{
public:
    Alligator() : AudioProcessor (BusesProperties()
        .withInput ("Input", juce::AudioChannelSet::stereo(), true)
        .withInput ("External", juce::AudioChannelSet::stereo(), false)
        .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
        state (*this, nullptr, "STATE", layout())
    {
        for (int c = 0; c < 2; ++c)
            for (int p = 0; p < numP; ++p) v[c][p] = state.getRawParameterValue (ids[p] + juce::String (c + 1));
    }

    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        const auto in = b.getMainInputChannelSet(), sc = b.getChannelSet (true, 1);
        return b.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
            && (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo())
            && (sc.isDisabled() || sc.size() <= 2);
    }

    void prepareToPlay (double sampleRate, int) override
    {
        sr = (float) sampleRate;
        for (int c = 0; c < 2; ++c)
        {
            auto& h = ch[c];
            h.filter = {}; h.env = h.phase = 0; h.note = -1; h.held = false; h.bend = 0;
            h.smCut = *v[c][cutoff]; h.smRes = *v[c][reso]; h.smSweep = *v[c][sweep];
            h.smDepth = *v[c][depth]; h.smByp = *v[c][bypass];
        }
    }
    void releaseResources() override {}

    void midi (const juce::MidiMessage& m)
    {
        const int base = (int) *state.getRawParameterValue ("midich");
        for (int c = 0; c < 2; ++c)
        {
            if (m.getChannel() != (c == 0 ? base : base % 16 + 1)) continue;
            auto& h = ch[c];
            if (m.isNoteOn()) { h.note = m.getNoteNumber(); h.held = true; h.phase = 0; }
            else if (m.isNoteOff() && m.getNoteNumber() == h.note) h.held = false;
            else if (m.isPitchWheel()) h.bend = (m.getPitchWheelValue() - 8192) / 8192.0f;
            else if (m.isControllerOfType (1)) h.mod = m.getControllerValue() / 127.0f;
            else if (m.isControllerOfType (7)) h.volume = m.getControllerValue() / 127.0f;
            else if (m.isAllNotesOff() || m.isAllSoundOff()) { h.held = false; h.note = -1; h.bend = 0; }
        }
    }

    static float lfo (int shape, float p, float a, float b)
    {
        if (shape == 4) return -std::cos (juce::MathConstants<float>::twoPi * p);
        if (shape == 5) return b;                                       // sample and hold
        if (shape == 6) return a + (b - a) * p * p * (3 - 2 * p);       // glides between random values
        if (shape == 0) return 1 - 4 * std::abs (p - 0.5f);
        if (shape == 1) return p < 0.5f ? 1.0f : -1.0f;
        return shape == 2 ? 2 * p - 1 : 1 - 2 * p;
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& events) override
    {
        juce::ScopedNoDenormals noDenormals;
        auto in = getBusBuffer (buffer, true, 0);
        auto sc = getBusBuffer (buffer, true, 1);
        auto out = getBusBuffer (buffer, false, 0);
        auto next = events.cbegin();
        const float sm = 1 - std::exp (-1 / (0.005f * sr));
        const bool link = *state.getRawParameterValue ("link") > 0.5f;
        const bool inv = *state.getRawParameterValue ("invert") > 0.5f;

        // host tempo and position for LFO sync
        const bool sync = *state.getRawParameterValue ("sync") > 0.5f;
        const double beats = 0.25 * std::exp2 ((double) state.getRawParameterValue ("div")->load());
        double bpm = 120, ppq = 0; bool playing = false;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                bpm = pos->getBpm().orFallback (120.0);
                if (auto q = pos->getPpqPosition()) { ppq = *q; playing = pos->getIsPlaying(); }
            }
        const float width = *state.getRawParameterValue ("width"), mix = *state.getRawParameterValue ("mix");
        const float vol = juce::Decibels::decibelsToGain (state.getRawParameterValue ("volume")->load());

        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            float wet[2];
            while (next != events.cend() && (*next).samplePosition <= i) { midi ((*next).getMessage()); ++next; }

            // read every input first: hosts may share input and output memory
            float x[2], ext[2];
            for (int c = 0; c < 2; ++c)
            {
                x[c] = in.getNumChannels() > 0 ? in.getSample (juce::jmin (c, in.getNumChannels() - 1), i) : 0.0f;
                ext[c] = sc.getNumChannels() > 0 ? sc.getSample (juce::jmin (c, sc.getNumChannels() - 1), i) : 0.0f;
            }

            float wav1 = 0;
            for (int c = 0; c < 2; ++c)
            {
                auto& h = ch[c];
                auto get = [&] (P p) { return v[c][p]->load(); };
                const bool gate = get (mode) > 0.5f;

                // envelope follower / gate (sensitivity = drive, or threshold in gate mode)
                const float key = std::abs (get (source) > 0.5f ? ext[c] : x[c]);
                float target;
                if (gate)
                    target = (h.held || key > juce::Decibels::decibelsToGain (-60 * get (sens))) ? 1.0f : 0.0f;
                else
                    target = juce::jmin (1.0f, key * juce::Decibels::decibelsToGain (-12 + 48 * get (sens)));
                const float ms = juce::jmax (0.1f, target > h.env ? get (attack) : get (release));
                h.env += (target - h.env) * (1 - std::exp (-1000 / (ms * sr)));

                // LFO; in Envelope mode a held MIDI note holds it at the start of its cycle
                if (sync && playing && ! (h.held && ! gate))
                {
                    const double cycles = (ppq + i * bpm / (60.0 * sr)) / beats;
                    h.phase = (float) (cycles - std::floor (cycles));
                }
                if (h.phase < h.prevPhase || (h.held && ! gate && h.prevPhase > 0))   // new cycle
                {
                    h.randA = h.randB;
                    h.randB = 2 * rng.nextFloat() - 1;
                }
                h.prevPhase = h.phase;
                float m = lfo ((int) get (wave), h.phase, h.randA, h.randB);
                if (c == 0) wav1 = m;
                else if (link) m = inv ? -wav1 : wav1;
                if (h.held && ! gate) h.phase = 0;
                else { h.phase += (sync ? (float) (bpm / (60.0 * beats)) : get (rate)) / sr; h.phase -= std::floor (h.phase); }

                h.smCut += sm * (get (cutoff) - h.smCut);
                h.smRes += sm * (get (reso) - h.smRes);
                h.smSweep += sm * (get (sweep) - h.smSweep);
                h.smDepth += sm * (get (depth) - h.smDepth);
                h.smByp += sm * (get (bypass) - h.smByp);

                const int d = (int) get (dest);
                float octaves = 7 * h.smSweep * h.env + 5 * h.bend;
                if (d != 2) octaves += 4 * h.smDepth * m;
                if (h.note >= 0) octaves += (h.note - 60) / 12.0f;   // note tracking around the knob setting
                const float fc = juce::jlimit (16.0f, sr * 0.45f, h.smCut * std::exp2 (octaves));
                const float g = std::tan (juce::MathConstants<float>::pi * fc / sr);
                const float k = 4.3f * juce::jmin (1.0f, h.smRes + h.mod);
                const float noise = 1.0e-5f * (rng.nextFloat() - 0.5f);   // lets self-oscillation start
                float y = h.filter.process (x[c] + noise, g, k);

                if (get (vca) > 0.5f)
                {
                    y *= h.env;
                    if (d != 0) y *= 1 - h.smDepth * (0.5f - 0.5f * m);
                }
                y *= h.volume;
                wet[c] = y;
                h.lfoLight = 0.5f + 0.5f * m;
            }
            // width (mid/side), dry/wet and volume, then per-channel bypass
            const float mid = 0.5f * (wet[0] + wet[1]) * (1 - juce::jmax (0.0f, width));
            const float side = 0.5f * (wet[0] - wet[1]) * (1 + juce::jmin (0.0f, width));
            for (int c = 0; c < 2; ++c)
            {
                const float w = c == 0 ? mid + side : mid - side;
                const float y = vol * (x[c] + mix * (w - x[c]));
                out.setSample (c, i, y + ch[c].smByp * (x[c] - y));
            }
        }
        for (auto& h : ch) h.meter = h.env;
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Alligator"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    juce::AudioProcessorParameter* getBypassParameter() const override { return nullptr; }
    void getStateInformation (juce::MemoryBlock& m) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary (*xml, m);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) state.replaceState (juce::ValueTree::fromXml (*xml));
    }

    APVTS state;
    Channel ch[2];
private:
    std::atomic<float>* v[2][numP] {};
    float sr = 44100;
    juce::Random rng;
};

static const juce::Colour ink (0xffeadfc4), panel (0xff4a1f2b), lamp (0xffffa32b);

// Rack-style front panel: machined knobs, metal toggle switches, engraved sections
struct Metal : juce::LookAndFeel_V4
{
    Metal()
    {
        setColour (juce::Slider::textBoxTextColourId, juce::Colour (0xff1f2023));
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
    }
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, juce::Slider& sl) override
    {
        const auto c = juce::Rectangle<int> (x, y, w, h).toFloat().getCentre();
        const juce::String kind = sl.getProperties()["kind"].toString();
        const float r = juce::jmin (w, h) * 0.5f - (kind.isEmpty() ? 7.0f : kind == "wave" ? 17.0f : 13.0f);
        g.setColour (juce::Colour (0xff1f2023));
        if (kind == "wave")
        {
            const char* shapes[] = { "M0 8 L5 0 L15 8", "M0 8 L0 0 L8 0 L8 8 L15 8", "M0 8 L13 0 L13 8", "M2 8 L2 0 L15 8",
                                     "M0 4 C3 -2 5 -2 7.5 4 C10 10 12 10 15 4", "M0 5 H4 V1 H8 V8 H11 V3 H15",
                                     "M0 6 C3 6 3 0 6 1 C9 2 8 8 11 7 C13 6 13 2 15 2" };
            for (int i = 0; i < 7; ++i)
            {
                const auto at = c.getPointOnCircumference (r + 12, a0 + (a1 - a0) * i / 6);
                g.setColour (juce::Colour (std::abs (pos * 6 - i) < 0.5f ? 0xffb3261e : 0xff1f2023));
                g.strokePath (juce::Drawable::parseSVGPath (shapes[i]), juce::PathStrokeType (1.7f),
                              juce::AffineTransform::translation (at.x - 7.5f, at.y - 4.0f));
            }
        }
        else if (kind == "dest")
        {
            const char* text[] = { "VCF", "BOTH", "VCA" };
            g.setFont (juce::FontOptions (9.5f, juce::Font::bold));
            for (int i = 0; i < 3; ++i)
            {
                const auto at = c.getPointOnCircumference (r + 13, a0 + (a1 - a0) * i / 2);
                g.drawText (text[i], juce::Rectangle<float> (28, 10).withCentre (at), juce::Justification::centred);
            }
        }
        else for (int i = 0; i <= 10; ++i)
        {
            const float a = a0 + (a1 - a0) * i / 10;
            g.drawLine ({ c.getPointOnCircumference (r + 2, a), c.getPointOnCircumference (r + 6, a) }, 1.0f);
        }
        const float a = a0 + (a1 - a0) * pos;
        auto circle = [&] (float rad, float dx, float dy) { return juce::Rectangle<float> (2 * rad, 2 * rad).withCentre ({ c.x + dx, c.y + dy }); };
        for (int i = 6; i > 0; --i)   // soft cast shadow, light from top left
        {
            g.setColour (juce::Colours::black.withAlpha (0.11f));
            g.fillEllipse (circle (r + i * 0.6f, 3, 5));
        }
        juce::Path grip;   // knurled skirt, turns with the knob
        for (int i = 0; i < 72; ++i)
        {
            const auto pt = c.getPointOnCircumference (i % 2 == 0 ? r : r - 1.8f, a + i * juce::MathConstants<float>::twoPi / 72);
            if (i == 0) grip.startNewSubPath (pt); else grip.lineTo (pt);
        }
        grip.closeSubPath();
        g.setGradientFill ({ juce::Colour (0xff6b6b70), c.x - r, c.y - r, juce::Colour (0xff050506), c.x + r * 0.6f, c.y + r, false });
        g.fillPath (grip);
        g.setGradientFill ({ juce::Colour (0xff08080a), c.x - r, c.y - r, juce::Colour (0xff55555a), c.x + r, c.y + r, false });
        g.fillEllipse (circle (r * 0.78f, 0, 0));
        const float cap = r * 0.68f;
        juce::ColourGradient metal (juce::Colour (0xff505156), c.x - cap, c.y - cap, juce::Colour (0xff0b0b0d), c.x + cap, c.y + cap, false);
        metal.addColour (0.45, juce::Colour (0xff232427));
        metal.addColour (0.62, juce::Colour (0xff37383d));
        g.setGradientFill (metal);
        g.fillEllipse (circle (cap, 0, 0));
        for (float q = 2.0f; q < cap; q += 1.6f)   // lathe marks
        {
            g.setColour (juce::Colours::black.withAlpha (0.07f));
            g.drawEllipse (circle (q, 0, 0), 0.6f);
        }
        g.setColour (juce::Colours::white.withAlpha (0.28f));
        g.drawEllipse (circle (cap - 0.5f, 0, 0), 0.8f);
        g.setColour (juce::Colour (0xffeceef0));
        g.drawLine ({ c.getPointOnCircumference (cap * 0.2f, a), c.getPointOnCircumference (cap - 1, a) }, 2.8f);
        g.setColour (juce::Colour (0xfff5efe0));
        g.drawLine ({ c.getPointOnCircumference (r * 0.8f, a), c.getPointOnCircumference (r - 2, a) }, 2.2f);
    }
    void drawToggleButton (juce::Graphics& g, juce::ToggleButton& t, bool, bool) override
    {
        const auto c = t.getLocalBounds().toFloat().getCentre();
        const float dir = t.getToggleState() ? -1.0f : 1.0f;
        const juce::Colour light (0xfff6f6f2), shade (0xff4e5054);
        g.setColour (juce::Colours::black.withAlpha (0.35f));
        g.fillEllipse (c.x - 9, c.y - 8, 24, 24);
        juce::Path nut;
        nut.addPolygon (c, 6, 13.0f);
        g.setGradientFill ({ light, c.x - 12, c.y - 12, shade, c.x + 12, c.y + 12, false });
        g.fillPath (nut);
        g.setColour (juce::Colour (0xff1b1c1e));
        g.fillEllipse (c.x - 7, c.y - 7, 14, 14);
        const float ty = c.y + dir * 18;
        juce::Path lever;
        lever.addQuadrilateral (c.x - 3, c.y, c.x + 3, c.y, c.x + 5.5f, ty, c.x - 5.5f, ty);
        g.setGradientFill ({ light, c.x - 5, c.y, shade, c.x + 6, c.y, false });
        g.fillPath (lever);
        g.setGradientFill ({ light, c.x - 3, ty - 4, shade, c.x + 6, ty + 5, true });
        g.fillEllipse (c.x - 6, ty - 6, 12, 12);
    }
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor (Alligator& t) : AudioProcessorEditor (t), proc (t)
    {
        setLookAndFeel (&metal);
        const int order[] = { bypass, source, mode, sens, attack, release, rate, wave, depth, dest, sweep, cutoff, reso, vca };
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < numP; ++i) add (ids[order[i]] + juce::String (c + 1), names[order[i]], 36 + i * 80 + (i >= 6 ? 24 : 0) + (i >= 7 ? 24 : 0), 58 + c * 180);
        add ("link", "LFO Link", 1214, 58); add ("invert", "Invert", 1214, 166); add ("midich", "MIDI Ch", 1214, 274);
        const char* extra[][2] = { { "sync", "Tempo Sync" }, { "div", "Division" }, { "width", "Width" }, { "mix", "Dry / Wet" }, { "volume", "Volume dB" } };
        for (int i = 0; i < 5; ++i) add (extra[i][0], extra[i][1], 36 + i * 80, 412);
        setSize (1328, 540);
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.setGradientFill ({ juce::Colour (0xffdfe1e2), 0, 0, juce::Colour (0xffa7abae), 0, 540, false });
        g.fillAll();
        g.setColour (juce::Colours::white.withAlpha (0.28f));
        for (int y = 0; y < 540; y += 2) g.drawHorizontalLine (y, 24, 1304);
        for (int x : { 0, 1304 })   // rack ears and screws
        {
            g.setColour (juce::Colour (0xff17171a));
            g.fillRect (x, 0, 24, 540);
            for (int y : { 16, 508 })
            {
                g.setColour (juce::Colour (0xffb9babd));
                g.fillEllipse (x + 4.0f, (float) y, 16, 16);
                g.setColour (juce::Colour (0xff45464a));
                g.drawLine (x + 7.0f, y + 12.0f, x + 17.0f, y + 4.0f, 2.0f);
            }
        }
        const auto ink = juce::Colour (0xff1f2023);
        g.setColour (ink);
        g.setFont (juce::FontOptions (22.0f, juce::Font::bold));
        g.drawText ("ALLIGATOR", 36, 8, 250, 26, juce::Justification::left);
        g.setFont (juce::FontOptions (12.0f));
        g.drawText ("STEREO RESONANT FILTER", 180, 12, 300, 20, juce::Justification::left);
        for (int c = 0; c < 2; ++c)
        {
            const int y = 36 + c * 180;
            auto section = [&] (const juce::String& name, int x, int w)
            {
                g.saveState();
                g.excludeClipRegion ({ x + 12, y, 110, 14 });
                g.setColour (ink.withAlpha (0.55f));
                g.drawRoundedRectangle (x + 2.0f, y + 6.0f, w - 4.0f, 162, 5, 1);
                g.restoreState();
                g.setColour (ink);
                g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
                g.drawText (name, x + 12, y, 110, 13, juce::Justification::centred);
            };
            section (juce::String (c + 1) + "  ENVELOPE", 36, 504);
            section ("LFO", 540, 344);
            section ("FILTER / VCA", 884, 320);
            drawLed (g, 528.0f, 122.0f + c * 180, juce::Colour (0xffff3b20), proc.ch[c].meter.load());
            drawLed (g, 625.0f, 122.0f + c * 180, juce::Colour (0xffffa514), proc.ch[c].lfoLight.load());
        }
        drawCroc (g, 850.0f, 418.0f);
        g.setColour (ink.withAlpha (0.55f));
        g.saveState();
        g.excludeClipRegion ({ 48, 395, 110, 14 });
        g.drawRoundedRectangle (38.0f, 402.0f, 396.0f, 130.0f, 5, 1);
        g.restoreState();
        g.setColour (ink);
        g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
        g.drawText ("SYNC / OUTPUT", 48, 395, 110, 13, juce::Justification::centred);
        g.setColour (ink);
        g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
        for (auto* b : buttons)
        {
            const auto text = b->getProperties();
            const auto r = b->getBounds();
            g.drawText (text["up"].toString(), r.getX() - 17, r.getY() - 15, 74, 13, juce::Justification::centred);
            g.drawText (text["down"].toString(), r.getX() - 17, r.getBottom() + 2, 74, 13, juce::Justification::centred);
        }
    }
private:
    // every control is bound to a host parameter, so moves are recorded as automation
    void add (const juce::String& id, const juce::String& name, int x, int y)
    {
        auto* param = proc.state.getParameter (id);
        auto* label = labels.add (new juce::Label ({}, name.toUpperCase()));
        label->setFont (juce::FontOptions (12.5f, juce::Font::bold));
        label->setColour (juce::Label::textColourId, juce::Colour (0xff1f2023));
        label->setJustificationType (juce::Justification::centred);
        label->setBounds (x, y, 80, 18);
        addAndMakeVisible (label);
        auto* choice = dynamic_cast<juce::AudioParameterChoice*> (param);
        const bool isBool = dynamic_cast<juce::AudioParameterBool*> (param) != nullptr;
        if (isBool || (choice != nullptr && choice->choices.size() == 2))
        {
            auto* b = buttons.add (new juce::ToggleButton());
            b->getProperties().set ("up", isBool ? "ON" : choice->choices[1].toUpperCase());
            b->getProperties().set ("down", isBool ? "OFF" : choice->choices[0].toUpperCase());
            b->setBounds (x + 20, y + 40, 40, 46);
            addAndMakeVisible (b);
            buttonAtt.add (new APVTS::ButtonAttachment (proc.state, id, *b));
            return;
        }
        auto* s = sliders.add (new juce::Slider (juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow));
        s->setTextBoxStyle (juce::Slider::TextBoxBelow, false, 78, 18);
        s->setBounds (x, y + 28, 80, 90);
        addAndMakeVisible (s);
        if (id.startsWith ("wave") || id.startsWith ("dest"))
        {
            s->getProperties().set ("kind", id.substring (0, 4));
            if (id.startsWith ("dest")) s->setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
            if (id.startsWith ("dest")) s->setBounds (x, y + 18, 80, 92);
        }
        if (id.startsWith ("wave")) s->setBounds (x - 8, y + 18, 96, 104);
        s->sendLookAndFeelChange();
        sliderAtt.add (new APVTS::SliderAttachment (proc.state, id, *s));
        if (choice == nullptr)
        {
            s->textFromValueFunction = [id] (double v) { return juce::String (v, id == "midich" || std::abs (v) >= 100 ? 0 : 2); };
            s->updateText();
        }
    }
    // a domed lamp in a chrome bezel, with a halo that follows its level
    static void drawLed (juce::Graphics& g, float cx, float cy, juce::Colour col, float level)
    {
        auto ring = [&] (float r) { return juce::Rectangle<float> (2 * r, 2 * r).withCentre ({ cx, cy }); };
        g.setGradientFill ({ col.withAlpha (0.75f * level), cx, cy, col.withAlpha (0.0f), cx + 20, cy, true });
        g.fillEllipse (ring (20));
        g.setGradientFill ({ juce::Colour (0xffe8e8e4), cx - 8, cy - 8, juce::Colour (0xff3c3d40), cx + 8, cy + 8, false });
        g.fillEllipse (ring (9));
        g.setColour (juce::Colour (0xff0b0b0c));
        g.fillEllipse (ring (6.8f));
        const auto lit = col.withMultipliedBrightness (0.3f + 0.7f * level);
        g.setGradientFill ({ lit.interpolatedWith (juce::Colours::white, 0.6f * level), cx - 1, cy - 1, lit.darker (0.5f), cx + 6, cy + 4, true });
        g.fillEllipse (ring (5.8f));
        g.setColour (juce::Colours::white.withAlpha (0.75f));
        g.fillEllipse (cx - 3.2f, cy - 3.6f, 2.8f, 2.2f);
    }
    // the mascot: a resting crocodile, engraved-badge style
    static void drawCroc (juce::Graphics& g, float x, float y)
    {
        const juce::Colour gold (0xff5d4a22), sage (0xff8fa083), deep (0xff4d5e4c);
        auto body = juce::Drawable::parseSVGPath (
            "M6 66 C2 44 26 36 34 48 C38 56 28 62 24 55 C16 56 22 74 52 74 C78 74 92 46 138 46 "
            "C168 46 182 52 196 50 C202 36 222 36 230 49 C252 57 282 58 306 55 C318 50 330 56 326 65 "
            "C322 71 300 70 278 72 C250 76 222 78 204 80 C190 90 160 94 130 92 C92 92 66 90 44 86 C22 84 9 78 6 66 Z");
        const auto at = juce::AffineTransform::translation (x, y);
        g.setGradientFill ({ sage, x, y + 40, deep, x, y + 94, false });
        g.fillPath (body, at);
        g.setColour (gold);
        g.strokePath (body, juce::PathStrokeType (1.4f), at);
        auto line = [&] (const char* d, float w) { g.strokePath (juce::Drawable::parseSVGPath (d), juce::PathStrokeType (w, juce::PathStrokeType::curved, juce::PathStrokeType::rounded), at); };
        line ("M62 68 L68 58 L76 62 L84 52 L93 56 L102 47 L111 52 L121 44 L130 49 L141 43 L150 48 L161 44 L170 49 L180 48", 1.3f);
        line ("M204 66 C232 70 272 64 316 63", 1.2f);                 // smile
        line ("M204 66 C200 64 199 61 200 58", 1.2f);
        line ("M207 49 C211 54 219 54 223 49", 1.8f);                 // closed eye
        line ("M208 51 L205 54 M215 53 L215 57 M222 51 L225 54", 0.9f);
        line ("M108 88 C110 98 100 100 92 100 M108 100 L92 100 M172 90 C176 98 186 100 196 100 L180 100", 2.2f);
        line ("M80 78 q7 5 14 0 q7 5 14 0 q7 5 14 0 q7 5 14 0 q7 5 14 0 q7 5 14 0", 0.8f);   // scales
        line ("M309 56 q4 -3 8 0", 1.2f);
        for (int i = 0; i < 5; ++i)   // a small blossom
        {
            const float a = i * juce::MathConstants<float>::twoPi / 5;
            g.setColour (juce::Colour (0xfff0d3cf));
            g.fillEllipse (x + 193 + 5 * std::sin (a) - 4, y + 42 - 5 * std::cos (a) - 4, 8, 8);
        }
        g.setColour (gold);
        g.fillEllipse (x + 190, y + 39, 6, 6);
    }
    void timerCallback() override { repaint(); }

    Alligator& proc;
    Metal metal;
    juce::OwnedArray<juce::Label> labels;
    juce::OwnedArray<juce::Slider> sliders;
    juce::OwnedArray<juce::ToggleButton> buttons;
    juce::OwnedArray<APVTS::SliderAttachment> sliderAtt;
    juce::OwnedArray<APVTS::ButtonAttachment> buttonAtt;
};

juce::AudioProcessorEditor* Alligator::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Alligator(); }
