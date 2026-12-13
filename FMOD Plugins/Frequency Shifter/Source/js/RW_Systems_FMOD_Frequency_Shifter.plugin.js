// FMOD Studio description for "RW Systems Frequency Shifter".
// The first argument of registerPluginDescription must match the DSP name in the
// C++ descriptor. Parameter keys must match the C++ param names exactly.

studio.plugins.registerPluginDescription("RW Systems Frequency Shifter", {
    companyName: "RW Systems",
    productName: "Frequency Shifter",

    parameters: {
        "shift": { displayName: "Shift" },
    },

    deckUi: {
        deckWidgetType: studio.ui.deckWidgetType.Layout,
        layout: studio.ui.layoutType.VBoxLayout,
        spacing: 6,
        contentsMargins: { left: 6, top: 6, right: 6, bottom: 6 },
        items: [
            { deckWidgetType: studio.ui.deckWidgetType.NumberBox, binding: "shift" },
        ],
    },
});
