/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "AudioControl.h"

/* Each device has one fixed route. CoreAudio 27.3 HALS_IOA2Control::GetPropertyData
 * reads the current value and looks up its name in the selectors array. */
template <class Dictionary, class Number, class String, class Array, class Boolean, class SetNumber>
static void piano_audio_add_data_source(Array *controls, uint32_t id, bool input, Boolean *readOnly, SetNumber number)
{
    // IOAudioTypes.h: kIOAudioSelectorControlSelectionValueInternal{Microphone,Speaker}.
    const uint32_t source = input ? 0x696d6963U : 0x6973706bU; // 'imic', 'ispk'
    // AudioHardwareBase.h: kAudioSelectorControlProperty{CurrentItem,AvailableItems,ItemName}.
    const uint32_t properties[] = {0x73636369U, 0x73636169U, 0x7363696eU}; // 'scci', 'scai', 'scin'
    Dictionary *control = Dictionary::withCapacity(9);
    Dictionary *item = Dictionary::withCapacity(2);
    String *name = String::withCString(input ? "Internal Microphone" : "Internal Speakers");
    Array *items = Array::withCapacity(1);
    Array *selectors = Array::withCapacity(3);
    bool ok = control && item && name && items && selectors;
    for (uint32_t property : properties) {
        if (!ok) break;
        Number *n = Number::withNumber(property, 32);
        ok = n && selectors->setObject(n);
        if (n) n->release();
    }
    if (ok && number(control, "control ID", id) &&
        number(control, "base class", 0x736c6374U) && // AudioHardwareBase.h: kAudioSelectorControlClassID 'slct'
        number(control, "class", 0x64737263U) &&      // kAudioDataSourceControlClassID 'dsrc'
        number(control, "scope", piano_audio_control_scope(input)) &&
        number(control, "element", PIANO_AUDIO_CONTROL_ELEMENT_MAIN) &&
        control->setObject("read only", readOnly) && number(control, "value", source) &&
        control->setObject("property selectors", selectors) &&
        number(item, "value", source) && item->setObject("name", name) &&
        items->setObject(item) && control->setObject("selectors", items))
        controls->setObject(control);
    if (selectors) selectors->release();
    if (items) items->release();
    if (name) name->release();
    if (item) item->release();
    if (control) control->release();
}
