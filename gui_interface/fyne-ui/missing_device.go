package main

// withMissingSelected keeps a saved sound card visible when it is not in the
// enumerated list (for example when connected to an older remote engine that
// does not append a "(not connected)" entry itself).  Without it the selector
// falls back to the first entry ("default").
func withMissingSelected(items []optionItem, selected string) []optionItem {
	if selected == "" || selected == "default" {
		return items
	}
	for _, it := range items {
		if it.ID == selected {
			return items
		}
	}
	out := make([]optionItem, 0, len(items)+1)
	out = append(out, items...)
	return append(out, optionItem{ID: selected, Name: selected + " (not connected)"})
}
