const showFeedbackButtonGroup = document.querySelector("#show-feedback-button-group");
const showFeedbackButton = document.querySelector("#show-feedback-button");
const crashModes = [...document.querySelectorAll("input[name=crash-report-sending]")];
const crashReportsWaitingGroup = document.querySelector("#crash-reports-waiting-group");
const crashReportsWaiting = document.querySelector("#crash-reports-waiting");
const crashReportsStatus = document.querySelector("#crash-reports-status");

// A build that doesn't send crash reports only chooses whether to keep them.
const crashModesWithoutSending = {
    ask: ["Keep on this computer", "Reports are kept on this computer until you delete them"],
    never: ["Don’t keep", "Nothing is kept"],
};
let canSendCrashReports = true;
let waitingCrashReportCount = 0;

function showWaitingCrashReports() {
    const count = waitingCrashReportCount;
    const state = canSendCrashReports ? "waiting" : "saved";
    crashReportsWaiting.textContent = `${count} ${count === 1 ? "report" : "reports"} ${state}`;
    crashReportsWaitingGroup.classList.toggle("hidden", count === 0);
}

function loadSettings(settings) {
    const variable = settings.configVariableDefinitions?.find(
        candidate => candidate.name === "ui.toolbar.show_feedback_button"
    );
    if (variable) {
        showFeedbackButton.checked = variable.value;
        showFeedbackButtonGroup.classList.remove("hidden");
    }

    if (settings.canSendCrashReports === false) {
        canSendCrashReports = false;
        crashModes.forEach(mode => {
            const [title, description] = crashModesWithoutSending[mode.value];
            const label = mode.closest(".crash-mode");
            label.querySelector(".crash-mode-title").textContent = title;
            label.querySelector(".description").textContent = description;
        });
        showWaitingCrashReports();
    }

    if (Object.hasOwn(settings, "crashReportSending")) {
        crashModes.forEach(mode => {
            mode.checked = mode.value === settings.crashReportSending;
        });
    }
}

showFeedbackButton.addEventListener("change", () => {
    ladybird.sendMessage("setConfigVariable", {
        name: "ui.toolbar.show_feedback_button",
        value: showFeedbackButton.checked,
    });
});

crashModes.forEach(mode => {
    mode.addEventListener("change", () => ladybird.sendMessage("setCrashReportSending", mode.value));
});

document.querySelector("#review-crash-reports").addEventListener("click", () => {
    location.href = "about:crashes";
});

document.querySelector("#open-crash-reports").addEventListener("click", () => {
    crashReportsStatus.hidden = true;
    ladybird.sendMessage("showCrashReports");
});

document.addEventListener("WebUILoaded", () => {
    ladybird.sendMessage("loadCrashReportsWaiting");
});

document.addEventListener("WebUIMessage", event => {
    const { name, data } = event.detail;
    if (name === "loadSettings") {
        loadSettings(data);
    } else if (name === "crashReportsStatus") {
        crashReportsStatus.textContent = data;
        crashReportsStatus.hidden = !data;
    } else if (name === "crashReportsWaiting") {
        waitingCrashReportCount = data;
        showWaitingCrashReports();
    }
});
