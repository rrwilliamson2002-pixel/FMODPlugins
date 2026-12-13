// FMOD Studio description for "RW Systems Formant Filter".
// The first argument of registerPluginDescription must match the DSP name in the
// C++ descriptor. Parameter keys must match the C++ param names exactly.
//
// Menu path in Studio: Plug-in Effects > RW Systems > Formant Filter
//
// Vowel presets are in defaultConfigurations (deck context menu of the plugin).

studio.plugins.registerPluginDescription("RW Systems Formant Filter", {
    companyName: "RW Systems",
    productName: "RW Systems Formant Filter",

    parameters: {
        "formant1": { displayName: "Formant 1 (X)" },
        "formant2": { displayName: "Formant 2 (Y)" },
        "q":        { displayName: "Resonance (Q)" },
        "lows":     { displayName: "Lows" },
        "highs":    { displayName: "Highs" },
    },

    defaultConfigurations: [
        { name: "A (father)", parameterValues: { "formant1": 730, "formant2": 1090, "q": 6.0 } },
        { name: "E (bed)",    parameterValues: { "formant1": 530, "formant2": 1840, "q": 7.0 } },
        { name: "I (see)",    parameterValues: { "formant1": 270, "formant2": 2290, "q": 8.0 } },
        { name: "O (go)",     parameterValues: { "formant1": 570, "formant2": 840,  "q": 6.5 } },
        { name: "U (boot)",   parameterValues: { "formant1": 300, "formant2": 870,  "q": 7.5 } },
    ],

    deckUi: {
        deckWidgetType: studio.ui.deckWidgetType.Layout,
        layout: studio.ui.layoutType.VBoxLayout,
        spacing: 8,
        contentsMargins: { left: 6, top: 6, right: 6, bottom: 6 },
        items: [
            // Formant position: two faders side by side
            {
                deckWidgetType: studio.ui.deckWidgetType.Layout,
                layout: studio.ui.layoutType.HBoxLayout,
                isFramed: true,
                spacing: 12,
                minimumHeight: 160,
                contentsMargins: { left: 8, top: 6, right: 8, bottom: 6 },
                items: [
                    { deckWidgetType: studio.ui.deckWidgetType.Fader, binding: "formant1" },
                    { deckWidgetType: studio.ui.deckWidgetType.Fader, binding: "formant2" },
                ],
            },

            // Resonance + dry band toggles in one row
            {
                deckWidgetType: studio.ui.deckWidgetType.Layout,
                layout: studio.ui.layoutType.HBoxLayout,
                isFramed: true,
                spacing: 10,
                contentsMargins: { left: 8, top: 6, right: 8, bottom: 6 },
                items: [
                    { deckWidgetType: studio.ui.deckWidgetType.Dial,   binding: "q" },
                    { deckWidgetType: studio.ui.deckWidgetType.Button, binding: "lows",  text: "Lows" },
                    { deckWidgetType: studio.ui.deckWidgetType.Button, binding: "highs", text: "Highs" },
                ],
            },
        ],
    },
});
