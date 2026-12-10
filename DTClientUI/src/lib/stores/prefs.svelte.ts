export type DetailView = "chart" | "table";

/** Preferences that live as long as the window. */
class Prefs {
  detailView = $state<DetailView>("chart");
  /** Width of the project sidebar in px. */
  sidebarWidth = $state(264);
  /** Share of the twin tab used by the variable tree, 0.2 to 0.8. */
  treeShare = $state(0.5);
}

export const prefs = new Prefs();
