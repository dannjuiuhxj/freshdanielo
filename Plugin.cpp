#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using APVTS = juce::AudioProcessorValueTreeState;

struct Preset { const char* name; float comp, tone; int mode; float rev; int room; float dly; int div; };
static const Preset presets[] = {
    { "Voz limpia",  35, 25, 1, 18, 1,  0, 2 },
    { "Voz urbana",  60, 40, 2, 15, 0, 20, 1 },
    { "Balada",      40, 30, 0, 45, 2, 15, 2 } };

static APVTS::ParameterLayout makeLayout()
{
    APVTS::ParameterLayout l;
    auto f = [&](const char* id, const char* name, float lo, float hi, float def, float skew = 1.0f) {
        l.add(std::make_unique<juce::AudioParameterFloat>(juce::ParameterID{id, 1}, name,
              juce::NormalisableRange<float>(lo, hi, 0.1f, skew), def)); };
    auto c = [&](const char* id, const char* name, juce::StringArray items, int def) {
        l.add(std::make_unique<juce::AudioParameterChoice>(juce::ParameterID{id, 1}, name, items, def)); };
    f("comp", "Compresor", 0, 100, 35);   f("tone", "Color", 0, 100, 25);
    f("rev", "Reverb", 0, 100, 18);       f("dly", "Delay", 0, 100, 0);
    c("mode", "Tipo de color", {"Calido", "Brillo", "Saturacion"}, 1);
    c("room", "Tipo de reverb", {"Placa", "Sala", "Grande"}, 1);
    c("div", "Tiempo de delay", {"1/16", "1/8", "1/4"}, 2);
    f("rlo", "Reverb corte graves", 20, 1000, 200, 0.5f);
    f("rhi", "Reverb corte agudos", 1000, 18000, 9000, 0.5f);
    f("dlo", "Delay corte graves", 20, 1000, 250, 0.5f);
    f("dhi", "Delay corte agudos", 1000, 18000, 6000, 0.5f);
    f("in", "Entrada dB", -18, 18, 0);    f("out", "Salida dB", -18, 18, 0);
    return l;
}

class Proc : public juce::AudioProcessor
{
public:
    APVTS state;
    std::atomic<float> inPeak {0}, outPeak {0};

    Proc() : AudioProcessor(BusesProperties()
                .withInput("In", juce::AudioChannelSet::stereo(), true)
                .withOutput("Out", juce::AudioChannelSet::stereo(), true)),
             state(*this, nullptr, "STATE", makeLayout()) {}

    float get(const char* id) const { return state.getRawParameterValue(id)->load(); }

    bool isBusesLayoutSupported(const BusesLayout& l) const override
    {
        auto o = l.getMainOutputChannelSet();
        return o == l.getMainInputChannelSet()
            && (o == juce::AudioChannelSet::mono() || o == juce::AudioChannelSet::stereo());
    }

    void prepareToPlay(double rate, int block) override
    {
        sr = rate;
        comp.prepare({ rate, (juce::uint32) block, 2 });
        comp.setAttack(5.0f); comp.setRelease(90.0f);
        reverb.setSampleRate(rate); reverb.reset();
        line.setSize(2, (int) (rate * 4)); line.clear(); pos = 0;
        rv.setSize(2, block); dl.setSize(2, block);
        time.reset(rate, 0.08); time.setCurrentAndTargetValue((float) (rate * 0.5));
        for (auto* bank : { hp, shelf, rlo, rhi, dlo, dhi })
            for (int i = 0; i < 2; ++i) bank[i].reset();
        lastIn = juce::Decibels::decibelsToGain(get("in"));
        lastOut = juce::Decibels::decibelsToGain(get("out"));
    }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int n = buf.getNumSamples();
        const int ch = juce::jmin(2, buf.getNumChannels());
        if (n == 0 || ch == 0) return;

        const float g = juce::Decibels::decibelsToGain(get("in"));
        buf.applyGainRamp(0, n, lastIn, g); lastIn = g;
        inPeak = buf.getMagnitude(0, n);

        const float amt = get("comp") / 100.0f, col = get("tone") / 100.0f;
        const int mode = (int) get("mode");
        comp.setThreshold(-35.0f * amt);
        comp.setRatio(1.0f + 5.0f * amt);
        const float makeup = juce::Decibels::decibelsToGain(14.0f * amt);

        const auto sc = mode == 0 ? juce::IIRCoefficients::makeLowShelf(sr, 250.0, 0.7, juce::Decibels::decibelsToGain(5.0f * col))
                      : juce::IIRCoefficients::makeHighShelf(sr, 6000.0, 0.7, juce::Decibels::decibelsToGain((mode == 1 ? 9.0f : 2.0f) * col));
        const float drive = 1.0f + col * (mode == 2 ? 5.0f : 1.0f);
        const float blend = col * (mode == 2 ? 1.0f : 0.25f);

        for (int c = 0; c < ch; ++c)
        {
            hp[c].setCoefficients(juce::IIRCoefficients::makeHighPass(sr, 80.0));
            shelf[c].setCoefficients(sc);
            auto* d = buf.getWritePointer(c);
            for (int i = 0; i < n; ++i)
            {
                float x = hp[c].processSingleSampleRaw(d[i]);
                if (amt > 0) x = comp.processSample(c, x) * makeup;
                x = shelf[c].processSingleSampleRaw(x);
                const float sat = std::tanh(drive * x) / std::sqrt(drive);
                d[i] = x + blend * (sat - x);
            }
        }

        double bpm = 120.0;
        if (auto* head = getPlayHead())
            if (auto p = head->getPosition())
                if (auto b = p->getBpm()) bpm = juce::jlimit(40.0, 300.0, *b);
        const double beats[] = { 0.25, 0.5, 1.0 };
        time.setTargetValue((float) (sr * 60.0 / bpm * beats[(int) get("div")]));

        rv.setSize(ch, n, false, false, true);
        dl.setSize(ch, n, false, false, true);
        const float send = get("dly") / 100.0f;
        const int len = line.getNumSamples();
        for (int i = 0; i < n; ++i)
        {
            float read = (float) pos - time.getNextValue();
            if (read < 0) read += (float) len;
            const int a = (int) read % len, b = (a + 1) % len;
            const float frac = read - std::floor(read);
            for (int c = 0; c < ch; ++c)
            {
                const float echo = line.getSample(c, a) * (1.0f - frac) + line.getSample(c, b) * frac;
                line.setSample(c, pos, buf.getSample(c, i) * send + echo * 0.35f);
                dl.setSample(c, i, echo);
            }
            pos = (pos + 1) % len;
        }

        const int room = (int) get("room");
        juce::Reverb::Parameters p;
        p.roomSize = room == 0 ? 0.6f : room == 1 ? 0.4f : 0.85f;
        p.damping  = room == 0 ? 0.2f : 0.5f;
        p.width = 1.0f; p.wetLevel = 0.33f; p.dryLevel = 0.0f;
        reverb.setParameters(p);
        for (int c = 0; c < ch; ++c) rv.copyFrom(c, 0, buf, c, 0, n);
        if (ch == 2) reverb.processStereo(rv.getWritePointer(0), rv.getWritePointer(1), n);
        else         reverb.processMono(rv.getWritePointer(0), n);

        const float revAmt = get("rev") / 100.0f * 0.5f;
        for (int c = 0; c < ch; ++c)
        {
            filter(rv, c, n, rlo[c], rhi[c], get("rlo"), get("rhi"));
            filter(dl, c, n, dlo[c], dhi[c], get("dlo"), get("dhi"));
            buf.addFrom(c, 0, rv, c, 0, n, revAmt);
            buf.addFrom(c, 0, dl, c, 0, n);
        }

        const float o = juce::Decibels::decibelsToGain(get("out"));
        buf.applyGainRamp(0, n, lastOut, o); lastOut = o;
        outPeak = buf.getMagnitude(0, n);
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "FRESHDANIELO"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 6.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& mb) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary(*xml, mb);
    }
    void setStateInformation(const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary(data, size))
            state.replaceState(juce::ValueTree::fromXml(*xml));
    }

private:
    void filter(juce::AudioBuffer<float>& b, int c, int n, juce::IIRFilter& lo, juce::IIRFilter& hi, float fl, float fh)
    {
        lo.setCoefficients(juce::IIRCoefficients::makeHighPass(sr, fl));
        hi.setCoefficients(juce::IIRCoefficients::makeLowPass(sr, juce::jmin((double) fh, sr * 0.45)));
        lo.processSamples(b.getWritePointer(c), n);
        hi.processSamples(b.getWritePointer(c), n);
    }
    double sr = 44100.0;
    juce::dsp::Compressor<float> comp;
    juce::Reverb reverb;
    juce::AudioBuffer<float> line, rv, dl;
    juce::IIRFilter hp[2], shelf[2], rlo[2], rhi[2], dlo[2], dhi[2];
    juce::SmoothedValue<float> time;
    int pos = 0;
    float lastIn = 1, lastOut = 1;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor(Proc& pr) : AudioProcessorEditor(pr), proc(pr)
    {
        look.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xff2ee6c5));
        look.setColour(juce::Slider::rotarySliderOutlineColourId, juce::Colour(0xff39305c));
        look.setColour(juce::Slider::thumbColourId, juce::Colour(0xffff5fa2));
        look.setColour(juce::Slider::trackColourId, juce::Colour(0xff2ee6c5));
        look.setColour(juce::ComboBox::backgroundColourId, juce::Colour(0xff2a2248));
        setLookAndFeel(&look);

        const char* knobIds[] = { "comp", "tone", "rev", "dly" };
        for (int i = 0; i < 4; ++i) add(knobs[i], knobIds[i], true);
        const char* ids[] = { "rlo", "rhi", "dlo", "dhi", "in", "out" };
        for (int i = 0; i < 6; ++i) add(bars[i], ids[i], false);

        const char* choiceIds[] = { "mode", "room", "div" };
        for (int i = 0; i < 3; ++i)
        {
            auto* param = dynamic_cast<juce::AudioParameterChoice*>(proc.state.getParameter(choiceIds[i]));
            boxes[i].addItemList(param->choices, 1);
            addAndMakeVisible(boxes[i]);
            boxAtt[i] = std::make_unique<APVTS::ComboBoxAttachment>(proc.state, choiceIds[i], boxes[i]);
        }
        for (int i = 0; i < 3; ++i) preset.addItem(presets[i].name, i + 1);
        preset.setTextWhenNothingSelected("Preajustes");
        preset.onChange = [this] {
            const int i = preset.getSelectedItemIndex();
            if (i < 0) return;
            const auto& s = presets[i];
            set("comp", s.comp); set("tone", s.tone); set("mode", (float) s.mode);
            set("rev", s.rev); set("room", (float) s.room); set("dly", s.dly); set("div", (float) s.div);
        };
        addAndMakeVisible(preset);
        setSize(680, 430);
        startTimerHz(30);
    }
    ~Editor() override { setLookAndFeel(nullptr); }

    void paint(juce::Graphics& g) override
    {
        g.setGradientFill({ juce::Colour(0xff1d1638), 0, 0, juce::Colour(0xff0b0914), 0, 430, false });
        g.fillAll();
        g.setColour(juce::Colour(0xff2ee6c5));
        g.setFont(juce::FontOptions(28.0f, juce::Font::bold));
        g.drawText("FRESHDANIELO", 20, 12, 300, 36, juce::Justification::centredLeft);

        const char* titles[] = { "COMPRESOR", "COLOR", "REVERB", "DELAY" };
        g.setFont(juce::FontOptions(14.0f, juce::Font::bold));
        for (int i = 0; i < 4; ++i)
        {
            const int x = 20 + i * 162;
            g.setColour(juce::Colour(0x18ffffff));
            g.fillRoundedRectangle((float) x, 62.0f, 154.0f, 282.0f, 14.0f);
            g.setColour(juce::Colours::white);
            g.drawText(titles[i], x, 70, 154, 20, juce::Justification::centred);
        }
        g.setFont(juce::FontOptions(11.0f));
        for (int x : { 352, 514 })
        {
            g.drawText("Corte graves", x, 260, 138, 14, juce::Justification::centred);
            g.drawText("Corte agudos", x, 300, 138, 14, juce::Justification::centred);
        }
        g.drawText("ENTRADA (dB)", 20, 354, 310, 14, juce::Justification::centredLeft);
        g.drawText("SALIDA (dB)", 350, 354, 310, 14, juce::Justification::centredLeft);
        meter(g, 20, inLevel);
        meter(g, 350, outLevel);
    }

    void resized() override
    {
        preset.setBounds(470, 18, 190, 28);
        for (int i = 0; i < 4; ++i) knobs[i].s.setBounds(30 + i * 162, 94, 134, 126);
        boxes[0].setBounds(190, 228, 138, 26);
        boxes[1].setBounds(352, 228, 138, 26);
        boxes[2].setBounds(514, 228, 138, 26);
        for (int i = 0; i < 4; ++i) bars[i].s.setBounds(352 + (i / 2) * 162, 274 + (i % 2) * 40, 138, 24);
        bars[4].s.setBounds(16, 370, 318, 28);
        bars[5].s.setBounds(346, 370, 318, 28);
    }

private:
    struct Control { juce::Slider s; std::unique_ptr<APVTS::SliderAttachment> a; };

    void add(Control& c, const char* id, bool knob)
    {
        c.s.setSliderStyle(knob ? juce::Slider::RotaryHorizontalVerticalDrag : juce::Slider::LinearHorizontal);
        const bool gain = juce::String(id) == "in" || juce::String(id) == "out";
        if (knob)      c.s.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 70, 20);
        else if (gain) c.s.setTextBoxStyle(juce::Slider::TextBoxRight, false, 56, 20);
        else           c.s.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        if (! knob && ! gain) c.s.setPopupDisplayEnabled(true, false, this);
        addAndMakeVisible(c.s);
        c.a = std::make_unique<APVTS::SliderAttachment>(proc.state, id, c.s);
    }
    void set(const char* id, float value)
    {
        auto* p = proc.state.getParameter(id);
        p->beginChangeGesture();
        p->setValueNotifyingHost(p->convertTo0to1(value));
        p->endChangeGesture();
    }
    void meter(juce::Graphics& g, int x, float level)
    {
        const float w = juce::jlimit(0.0f, 1.0f, (juce::Decibels::gainToDecibels(level) + 60.0f) / 60.0f);
        g.setColour(juce::Colour(0xff2a2248));
        g.fillRect(x, 404, 310, 8);
        g.setColour(level >= 1.0f ? juce::Colours::red : juce::Colour(0xff2ee6c5));
        g.fillRect((float) x, 404.0f, 310.0f * w, 8.0f);
    }
    void timerCallback() override
    {
        inLevel = juce::jmax(proc.inPeak.load(), inLevel * 0.85f);
        outLevel = juce::jmax(proc.outPeak.load(), outLevel * 0.85f);
        repaint(0, 400, 680, 16);
    }
    Proc& proc;
    juce::LookAndFeel_V4 look;
    Control knobs[4], bars[6];
    juce::ComboBox boxes[3], preset;
    std::unique_ptr<APVTS::ComboBoxAttachment> boxAtt[3];
    float inLevel = 0, outLevel = 0;
};

juce::AudioProcessorEditor* Proc::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Proc(); }
