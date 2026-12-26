// Looks at a preset before the editor is touched. A file that cannot be a preset is refused with a
// reason; small damage (a number as id, a cable without ends) is repaired on a copy. main.js clears the
// canvas only after this has passed, so a bad file never costs the patch that is open.

const ID = /^[A-Za-z0-9_-]{1,48}$/;         // widget ids end up as DOM ids and in CSS selectors
const PORT = /^[A-Za-z0-9_.:-]{1,48}$/;
const TYPE = /^[a-z0-9-]{1,40}$/;
const COLOR = /^(#[0-9a-f]{3,8}|[a-z]{3,20}|(rgb|hsl)a?\([\d\s.,%/]+\))$/i;
const MAX_WIDGETS = 2000;
const MAX_CONNECTIONS = 20000;

const isObject = (value) => value !== null && typeof value === "object" && !Array.isArray(value);

// options.reserved(id): true for an id the page itself already uses.
// Returns { data, notes }: the cleaned copy and one line per repair. Throws an Error that says why not.
export function checkPresetData(input, { reserved = () => false } = {}) {
  if (!isObject(input)) throw new Error("this is not a preset (no JSON object)");
  const paged = isObject(input.pages) && isObject(input.pages.generator) && isObject(input.pages.fx);
  if (!paged && !Array.isArray(input.widgets)) throw new Error("this file holds no preset (no widgets)");

  const data = JSON.parse(JSON.stringify(input));
  const notes = [];
  const lists = paged ? [data.pages.generator, data.pages.fx] : [data];
  lists.forEach((list) => {
    if (!Array.isArray(list.widgets)) list.widgets = [];
    if (!Array.isArray(list.connections)) list.connections = [];
  });
  if (lists.reduce((sum, list) => sum + list.widgets.length, 0) > MAX_WIDGETS) throw new Error("too many widgets");
  if (lists.reduce((sum, list) => sum + list.connections.length, 0) > MAX_CONNECTIONS) throw new Error("too many cables");

  // Ids: text, usable in the page, and each only once. A renamed id is followed by its cables.
  const renamed = new Map();
  const taken = new Set();
  let highest = 0;
  lists.forEach((list) => list.widgets.forEach((widget) => {
    const number = isObject(widget) ? /^widget-(\d+)$/.exec(String(widget.id)) : null;
    if (number) highest = Math.max(highest, Number(number[1]));
  }));
  let droppedWidgets = 0;
  lists.forEach((list) => {
    list.widgets = list.widgets.filter((widget) => {
      if (!isObject(widget) || typeof widget.type !== "string" || !TYPE.test(widget.type)) {
        droppedWidgets += 1;
        return false;
      }
      const original = typeof widget.id === "number" ? String(widget.id) : widget.id;
      let id = original;
      if (typeof id !== "string" || !ID.test(id) || taken.has(id) || reserved(id)) {
        if (typeof original === "string" && taken.has(original)) { // a second widget with the same id
          droppedWidgets += 1;
          return false;
        }
        highest += 1;
        id = `widget-${highest}`;
        if (typeof original === "string") renamed.set(original, id);
      }
      taken.add(id);
      widget.id = id;
      if (widget.label !== undefined && typeof widget.label !== "string") widget.label = String(widget.label);
      if (widget.params !== undefined && !isObject(widget.params)) widget.params = {};
      if (widget.ui !== undefined) {
        if (!isObject(widget.ui)) widget.ui = {};
        widget.ui.x = Number(widget.ui.x) || 0;
        widget.ui.y = Number(widget.ui.y) || 0;
        if (widget.ui.pageId !== undefined && typeof widget.ui.pageId !== "string") delete widget.ui.pageId;
      } else {
        widget.x = Number(widget.x) || 0;
        widget.y = Number(widget.y) || 0;
      }
      return true;
    });
  });
  if (droppedWidgets) notes.push(`${droppedWidgets} widget(s) without a usable type or id were left out.`);
  if (renamed.size) notes.push(`${renamed.size} widget id(s) were not usable and got a new one.`);

  const end = (value) => {
    if (!isObject(value) || typeof value.portId !== "string" || !PORT.test(value.portId)) return null;
    const widgetId = typeof value.widgetId === "number" ? String(value.widgetId) : value.widgetId;
    if (typeof widgetId !== "string") return null;
    const id = renamed.get(widgetId) || widgetId;
    return ID.test(id) ? { widgetId: id, portId: value.portId } : null;
  };
  const cableIds = new Set();
  let cableNumber = 0;
  lists.forEach((list) => list.connections.forEach((cable) => {
    const number = isObject(cable) ? /^conn-(\d+)$/.exec(String(cable.id)) : null;
    if (number) cableNumber = Math.max(cableNumber, Number(number[1]));
  }));
  let droppedCables = 0;
  lists.forEach((list) => {
    list.connections = list.connections.filter((cable) => {
      const from = isObject(cable) ? end(cable.from) : null;
      const to = isObject(cable) ? end(cable.to) : null;
      if (!from || !to) {
        droppedCables += 1;
        return false;
      }
      cable.from = from;
      cable.to = to;
      let id = typeof cable.id === "number" ? String(cable.id) : cable.id;
      if (typeof id !== "string" || !ID.test(id) || cableIds.has(id)) {
        cableNumber += 1;
        id = `conn-${cableNumber}`;
      }
      cableIds.add(id);
      cable.id = id;
      if (cable.color !== undefined && (typeof cable.color !== "string" || !COLOR.test(cable.color))) delete cable.color;
      return true;
    });
  });
  if (droppedCables) notes.push(`${droppedCables} damaged cable(s) were left out.`);

  if (renamed.size && Array.isArray(data.lcdLayouts)) {
    data.lcdLayouts.forEach((layout) => (Array.isArray(layout?.items) ? layout.items : []).forEach((item) => {
      if (isObject(item) && renamed.has(item.id)) item.id = renamed.get(item.id);
    }));
  }
  return { data, notes };
}
