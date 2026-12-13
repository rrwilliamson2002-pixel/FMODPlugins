// FMOD Studio description for "RW Systems Upward Expander".
// The first argument of registerPluginDescription must match the DSP name in the
// C++ descriptor. Parameter keys must match the C++ param names exactly.
//
// Boosts the part of the signal ABOVE the threshold (the opposite of a compressor).

studio.plugins.registerPluginDescription("RW Systems Upward Expander", {
    companyName: "RW Systems",
    productName: "Upward Expander",

    parameters: {
        "threshold": { displayName: "Threshold" },
        "ratio":     { displayName: "Ratio" },
        "knee":      { displayName: "Knee" },
        "attack":    { displayName: "Attack" },
        "release":   { displayName: "Release" },
        "maxgain":   { displayName: "Max Boost" },
        "gain":      { displayName: "Gain" },
    },

    defaultConfigurations: [
        { name: "Gentle Punch",  parameterValues: { "threshold": -24, "ratio": 1.4, "knee": 8,  "attack": 10, "release": 150, "maxgain": 6,  "gain": 0 } },
        { name: "Transient Lift", parameterValues: { "threshold": -30, "ratio": 2.0, "knee": 6,  "attack": 2,  "release": 80,  "maxgain": 9,  "gain": 0 } },
        { name: "Wide Dynamics", parameterValues: { "threshold": -18, "ratio": 2.5, "knee": 12, "attack": 20, "release": 300, "maxgain": 12, "gain": -3 } },
    ],

    deckUi: {
        deckWidgetType: studio.ui.deckWidgetType.Layout,
        layout: studio.ui.layoutType.HBoxLayout,
        spacing: 8,
        contentsMargins: { left: 6, top: 6, right: 6, bottom: 6 },
        items: [
            // Detection
            {
                deckWidgetType: studio.ui.deckWidgetType.Layout,
                layout: studio.ui.layoutType.VBoxLayout,
                isFramed: true,
                spacing: 4,
                contentsMargins: { left: 8, top: 6, right: 8, bottom: 6 },
                items: [
                    { deckWidgetType: studio.ui.deckWidgetType.Label, text: "LEVEL" },
                    {
                        deckWidgetType: studio.ui.deckWidgetType.Layout,
                        layout: studio.ui.layoutType.HBoxLayout,
                        spacing: 6,
                        items: [
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "threshold" },
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "ratio" },
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "knee" },
                        ],
                    },
                ],
            },

            // Timing
            {
                deckWidgetType: studio.ui.deckWidgetType.Layout,
                layout: studio.ui.layoutType.VBoxLayout,
                isFramed: true,
                spacing: 4,
                contentsMargins: { left: 8, top: 6, right: 8, bottom: 6 },
                items: [
                    { deckWidgetType: studio.ui.deckWidgetType.Label, text: "TIMING" },
                    {
                        deckWidgetType: studio.ui.deckWidgetType.Layout,
                        layout: studio.ui.layoutType.HBoxLayout,
                        spacing: 6,
                        items: [
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "attack" },
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "release" },
                        ],
                    },
                ],
            },

            // Output
            {
                deckWidgetType: studio.ui.deckWidgetType.Layout,
                layout: studio.ui.layoutType.VBoxLayout,
                isFramed: true,
                spacing: 4,
                contentsMargins: { left: 8, top: 6, right: 8, bottom: 6 },
                items: [
                    { deckWidgetType: studio.ui.deckWidgetType.Label, text: "OUTPUT" },
                    {
                        deckWidgetType: studio.ui.deckWidgetType.Layout,
                        layout: studio.ui.layoutType.HBoxLayout,
                        spacing: 6,
                        items: [
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "maxgain" },
                            { deckWidgetType: studio.ui.deckWidgetType.Dial, binding: "gain" },
                        ],
                    },
                ],
            },
        ],
    },
});
