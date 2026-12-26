// What ended the last run of the device, if that was not on purpose (main/features/system/crash_report.hpp):
// a notice that stays until it is closed, and Settings > Last crash.

const $ = (id) => document.getElementById(id);

// deps: { showToast(text), openSettings() }
export function createCrashReport(deps) {
  async function request(options) {
    const res = await fetch("/api/crash", options);
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    return res.json();
  }

  function show(report) {
    const present = report.present === true;
    $("settingsCrashSection").hidden = !present;
    $("crashNotice").hidden = !present || report.seen === true;
    if (!present) return;
    $("crashNoticeText").textContent = `${report.title}. The device restarted by itself.`;
    $("crashTitle").textContent = report.detail ? `${report.title}: ${report.detail}` : report.title;
    const facts = [["Firmware", report.version], ["Task", report.task], ["Program counter", report.pc],
      ["Return address", report.ra], ["Cause", report.cause], ["Address", report.address]];
    $("crashFacts").replaceChildren(...facts.filter(([, value]) => value).flatMap(([name, value]) => {
      const term = document.createElement("dt");
      term.textContent = name;
      const description = document.createElement("dd");
      description.textContent = value;
      return [term, description];
    }));
    $("crashDump").hidden = report.dump !== true;
  }

  async function load() {
    try {
      show(await request());
    } catch {
      show({}); // older firmware
    }
  }

  async function change(body, failure) {
    try {
      show(await request({ method: "POST", body: JSON.stringify(body) }));
    } catch (err) {
      deps.showToast(`${failure}: ${err.message}`);
    }
  }

  const close = () => {
    $("crashNotice").hidden = true;
    return change({ seen: true }, "The notice was not marked as read");
  };
  $("crashNoticeClose").addEventListener("click", close);
  $("crashNoticeDetails").addEventListener("click", async () => {
    await close();
    await deps.openSettings();
    $("settingsCrashSection").scrollIntoView();
  });
  $("crashDownload").addEventListener("click", () => {
    Object.assign(document.createElement("a"), { href: "/api/crash/dump", download: "espressynth-coredump.bin" }).click();
  });
  $("crashDelete").addEventListener("click", () => {
    if (confirm("Delete the crash report and its core dump from the device?")) change({ delete: true }, "The report was not deleted");
  });

  return { load };
}
