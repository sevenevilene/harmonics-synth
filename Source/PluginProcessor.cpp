#include "PluginProcessor.h"

#include "PluginEditor.h"

using namespace harmonics;

const juce::StringArray HarmonicsAudioProcessor::spectrumNames {
    "saw", "square", "triangle", "sine", "even", "organ", "bell", "clear", "tilt", "formant", "lfo"
};
const juce::StringArray HarmonicsAudioProcessor::learnableIDs {
    "tilt", "center", "width", "amount", "weight", "spread", "reach", "attack", "release", "volume"
};
const juce::StringArray HarmonicsAudioProcessor::panCurveNames { "centre", "spread", "alternate", "log", "log-side" };

namespace
{
juce::NormalisableRange<float> logRange (float lo, float hi)
{
    return { lo, hi,
             [] (float a, float b, float t) { return a * std::pow (b / a, t); },
             [] (float a, float b, float v) { return std::log (v / a) / std::log (b / a); },
             [] (float a, float b, float v) { return juce::jlimit (a, b, v); } };
}

juce::String tableToString (const Table& table)
{
    juce::StringArray values;
    for (auto& v : table)
        values.add (juce::String (v.load(), 6));
    return values.joinIntoString (" ");
}

void tableFromString (Table& table, const juce::String& text)
{
    const auto values = juce::StringArray::fromTokens (text, " ", {});
    if (values.size() == numSlots)
        for (int i = 0; i < numSlots; ++i)
            table[(size_t) i].store (values[i].getFloatValue());
}
} // namespace

void OutputTap::push (const float* left, const float* right, int numSamples) noexcept
{
    int pos = writePos.load (std::memory_order_relaxed);
    for (int i = 0; i < numSamples; ++i)
    {
        samples[0][(size_t) pos].store (left[i], std::memory_order_relaxed);
        samples[1][(size_t) pos].store (right[i], std::memory_order_relaxed);
        pos = (pos + 1) & (size - 1);
    }
    writePos.store (pos, std::memory_order_release);
}

void OutputTap::copyLatest (int channel, float* dest, int numSamples) const noexcept
{
    int pos = (writePos.load (std::memory_order_acquire) - numSamples) & (size - 1);
    for (int i = 0; i < numSamples; ++i)
    {
        dest[i] = samples[(size_t) channel][(size_t) pos].load (std::memory_order_relaxed);
        pos = (pos + 1) & (size - 1);
    }
}

juce::AudioProcessorValueTreeState::ParameterLayout HarmonicsAudioProcessor::createLayout()
{
    using Float = juce::AudioParameterFloat;
    using Range = juce::NormalisableRange<float>;
    const auto id = [] (const char* name) { return juce::ParameterID { name, 1 }; };
    const auto decimals = [] (int places)
    {
        return juce::AudioParameterFloatAttributes().withStringFromValueFunction (
            [places] (float v, int) { return juce::String (v, places); });
    };

    // Same names, ranges and defaults as the Pd prototype, except weight, which
    // replaces its subs (the level of the subharmonic side only).
    return {
        std::make_unique<Float> (id ("attack"), "Attack", logRange (1.0f, 2000.0f), 10.0f, decimals (0)),
        std::make_unique<Float> (id ("release"), "Release", logRange (5.0f, 5000.0f), 300.0f, decimals (0)),
        std::make_unique<Float> (id ("volume"), "Volume", Range (0.0f, 1.0f), 0.7f, decimals (2)),
        std::make_unique<Float> (id ("weight"), "Weight", Range (-1.0f, 1.0f), 0.0f, decimals (2)),
        std::make_unique<Float> (id ("tilt"), "Tilt", Range (0.0f, 3.0f), 1.0f, decimals (2)),
        std::make_unique<Float> (id ("center"), "Center", Range (1.0f, 32.0f), 8.0f, decimals (1)),
        std::make_unique<Float> (id ("width"), "Width", Range (0.5f, 8.0f), 2.0f, decimals (2)),
        std::make_unique<Float> (id ("amount"), "Amount", Range (0.0f, 4.0f), 1.0f, decimals (2)),
        std::make_unique<Float> (id ("spread"), "Spread", Range (-1.0f, 1.0f), 0.8f, decimals (2)),
        std::make_unique<Float> (id ("reach"), "Reach", logRange (1.0f, 64.0f), 16.0f, decimals (1)),
        std::make_unique<juce::AudioParameterBool> (id ("glide"), "Glide", false),
        std::make_unique<juce::AudioParameterChoice> (id ("spectrum"), "Spectrum", spectrumNames, (int) Spectrum::saw),
        std::make_unique<juce::AudioParameterChoice> (id ("panCurve"), "Pan Curve", panCurveNames, (int) PanCurve::log)
    };
}

HarmonicsAudioProcessor::HarmonicsAudioProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "Harmonics", createLayout())
{
    attack = apvts.getRawParameterValue ("attack");
    release = apvts.getRawParameterValue ("release");
    volume = apvts.getRawParameterValue ("volume");
    weight = apvts.getRawParameterValue ("weight");
    tilt = apvts.getRawParameterValue ("tilt");
    center = apvts.getRawParameterValue ("center");
    width = apvts.getRawParameterValue ("width");
    amount = apvts.getRawParameterValue ("amount");
    spread = apvts.getRawParameterValue ("spread");
    reach = apvts.getRawParameterValue ("reach");
    glide = apvts.getRawParameterValue ("glide");
    spectrum = apvts.getRawParameterValue ("spectrum");
    panCurve = apvts.getRawParameterValue ("panCurve");

    jassert (learnableIDs.size() <= (int) pendingValue.size());
    for (auto& t : controllerTarget)
        t = -1;
    for (auto& v : pendingValue)
        v = -1.0f;
    startTimerHz (60);
}

int HarmonicsAudioProcessor::controllerFor (int index) const
{
    for (size_t cc = 0; cc < controllerTarget.size(); ++cc)
        if (controllerTarget[cc].load() == index)
            return (int) cc;
    return -1;
}

void HarmonicsAudioProcessor::forgetController (int index)
{
    for (auto& t : controllerTarget)
    {
        int expected = index;
        t.compare_exchange_strong (expected, -1);
    }
}

void HarmonicsAudioProcessor::timerCallback()
{
    for (int i = 0; i < learnableIDs.size(); ++i)
    {
        const float value = pendingValue[(size_t) i].exchange (-1.0f);
        if (value < 0.0f)
            continue;
        if (auto* p = apvts.getParameter (learnableIDs[i]); p != nullptr && ! juce::approximatelyEqual (p->getValue(), value))
            p->setValueNotifyingHost (value);
    }
}

void HarmonicsAudioProcessor::prepareToPlay (double newSampleRate, int)
{
    sampleRate = newSampleRate;
    engine.prepare (sampleRate);
    keyboardState.reset();
}

bool HarmonicsAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
}

EnvelopeSettings HarmonicsAudioProcessor::envelopeSettings() const
{
    return { attack->load(), release->load(), glide->load() > 0.5f };
}

HarmonicsAudioProcessor::Controls HarmonicsAudioProcessor::readControls() const
{
    return { spectrum->load(), tilt->load(), center->load(), width->load(),
             weight->load(), panCurve->load(), spread->load(), reach->load(),
             modWheel.load() * amount->load() };
}

// Rewrites the tables when a preset, pan curve or one of their sliders changed,
// following the prototype's rules: the algorithm sliders only redraw while an
// algorithm is selected and the pan sliders only while a curve is selected, so
// that hand-drawn tables are kept.
void HarmonicsAudioProcessor::updateTables()
{
    const juce::SpinLock::ScopedTryLockType lock (stateLock);
    if (! lock.isLocked())
        return; // a saved state is being loaded right now

    const auto now = readControls();
    const auto mode = (Spectrum) juce::roundToInt (now.spectrum);
    const auto curve = (PanCurve) juce::roundToInt (now.panCurve);

    bool fillAmps = spectrumRefill.exchange (false);
    bool fillPan = panRefill.exchange (false);

    if (keepTables.exchange (false))
    {
        // The tables were just restored from a saved state: don't redraw them.
    }
    else if (! seenValid)
    {
        fillAmps = fillPan = true;
    }
    else
    {
        const auto changed = [] (float a, float b) { return ! juce::exactlyEqual (a, b); };
        fillAmps = fillAmps || changed (now.spectrum, seen.spectrum) || changed (now.weight, seen.weight)
                   || (mode >= Spectrum::tilt && (changed (now.tilt, seen.tilt) || changed (now.center, seen.center)
                                                  || changed (now.width, seen.width)))
                   || (mode >= Spectrum::formant && changed (now.morph, seen.morph));
        fillPan = fillPan || changed (now.panCurve, seen.panCurve)
                  || (curve != PanCurve::centre && (changed (now.spread, seen.spread) || changed (now.reach, seen.reach)));
    }

    seen = now;
    seenValid = true;

    // Spread and log-side balance themselves against the levels, so they follow them.
    fillPan = fillPan || (fillAmps && (curve == PanCurve::spread || curve == PanCurve::logSide));

    if (fillAmps)
        fillSpectrum (engine.tables.amps, { mode, now.tilt, now.center, now.width, now.weight, now.morph });
    if (fillPan)
        fillPans (engine.tables.panL, engine.tables.panR, curve, now.spread, now.reach, engine.tables.amps);
}

void HarmonicsAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = buffer.getNumSamples();

    if (buffer.getNumChannels() < 2)
    {
        buffer.clear();
        return;
    }

    // Wheel moves arrive as MIDI ahead of the tables, so the mod wheel takes
    // effect in this block.
    for (const auto metadata : midi)
    {
        const auto message = metadata.getMessage();
        if (message.isPitchWheel())
            pitchWheel = juce::jlimit (-1.0f, 1.0f, (float) (message.getPitchWheelValue() - 8192) / 8191.0f);
        else if (message.isControllerOfType (1))
            modWheel = (float) message.getControllerValue() / 127.0f;
        else if (message.isResetAllControllers())
            pitchWheel = modWheel = 0.0f;

        if (message.isController() && message.getControllerNumber() < (int) controllerTarget.size())
        {
            const int cc = message.getControllerNumber();
            if (const int index = learning.exchange (-1); index >= 0)
            {
                forgetController (index);           // one controller per parameter
                controllerTarget[(size_t) cc] = index;
            }
            if (const int index = controllerTarget[(size_t) cc].load(); index >= 0)
                pendingValue[(size_t) index] = (float) message.getControllerValue() / 127.0f;
        }
    }

    updateTables();
    keyboardState.processNextMidiBuffer (midi, 0, numSamples, true);
    engine.setPitchBend (pitchWheel.load());

    const auto settings = envelopeSettings();
    const float master = volume->load();
    auto* left = buffer.getWritePointer (0);
    auto* right = buffer.getWritePointer (1);
    int pos = 0;

    for (const auto metadata : midi)
    {
        const int at = juce::jlimit (pos, numSamples, metadata.samplePosition);
        engine.render (left + pos, right + pos, at - pos, settings, master);
        pos = at;

        const auto message = metadata.getMessage();
        if (message.isNoteOn())
            engine.noteOn (message.getNoteNumber(), message.getFloatVelocity(), settings);
        else if (message.isNoteOff())
            engine.noteOff (message.getNoteNumber(), settings);
        else if (message.isAllNotesOff() || message.isAllSoundOff())
            engine.allNotesOff (settings);
    }

    engine.render (left + pos, right + pos, numSamples - pos, settings, master);
    outputTap.push (left, right, numSamples);

    for (int channel = 2; channel < buffer.getNumChannels(); ++channel)
        buffer.clear (channel, 0, numSamples);
}

void HarmonicsAudioProcessor::applySpectrum (Spectrum mode)
{
    if (auto* p = apvts.getParameter ("spectrum"))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 ((float) mode));
        p->endChangeGesture();
    }
    spectrumRefill = true;
}

void HarmonicsAudioProcessor::applyPanCurve (PanCurve curve)
{
    if (auto* p = apvts.getParameter ("panCurve"))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 ((float) curve));
        p->endChangeGesture();
    }
    panRefill = true;
}

void HarmonicsAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    state.removeChild (state.getChildWithName ("Tables"), nullptr);

    juce::ValueTree tables ("Tables");
    tables.setProperty ("amps", tableToString (engine.tables.amps), nullptr);
    tables.setProperty ("panL", tableToString (engine.tables.panL), nullptr);
    tables.setProperty ("panR", tableToString (engine.tables.panR), nullptr);
    state.appendChild (tables, nullptr);

    state.removeChild (state.getChildWithName ("MidiLearn"), nullptr);
    juce::ValueTree midiLearn ("MidiLearn");
    for (int i = 0; i < learnableIDs.size(); ++i)
        if (const int cc = controllerFor (i); cc >= 0)
            midiLearn.setProperty (learnableIDs[i], cc, nullptr);
    state.appendChild (midiLearn, nullptr);

    if (const auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void HarmonicsAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    const auto xml = getXmlFromBinary (data, sizeInBytes);
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType()))
        return;

    auto state = juce::ValueTree::fromXml (*xml);
    const auto tables = state.getChildWithName ("Tables");
    auto midiLearn = state.getChildWithName ("MidiLearn");

    // States saved before weight replaced subs: subs s (harmonics in full,
    // subharmonics at s) is weight 1 - s, and a learned controller moves along.
    if (auto subs = state.getChildWithProperty ("id", "subs");
        subs.isValid() && ! state.getChildWithProperty ("id", "weight").isValid())
    {
        subs.setProperty ("value", 1.0f - (float) subs["value"], nullptr);
        subs.setProperty ("id", "weight", nullptr);
        if (midiLearn.hasProperty ("subs"))
        {
            midiLearn.setProperty ("weight", midiLearn["subs"], nullptr);
            midiLearn.removeProperty ("subs", nullptr);
        }
    }

    const juce::SpinLock::ScopedLockType lock (stateLock);
    apvts.replaceState (state);

    for (auto& t : controllerTarget)
        t = -1;
    for (int i = 0; i < learnableIDs.size(); ++i)
        if (const int cc = (int) midiLearn.getProperty (learnableIDs[i], -1); cc >= 0 && cc < (int) controllerTarget.size())
            controllerTarget[(size_t) cc] = i;

    if (tables.isValid())
    {
        tableFromString (engine.tables.amps, tables["amps"].toString());
        tableFromString (engine.tables.panL, tables["panL"].toString());
        tableFromString (engine.tables.panR, tables["panR"].toString());
        keepTables = true;
    }
}

juce::AudioProcessorEditor* HarmonicsAudioProcessor::createEditor()
{
    return new HarmonicsAudioProcessorEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new HarmonicsAudioProcessor();
}
