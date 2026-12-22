window.craApp = {
    copy(text) { return navigator.clipboard.writeText(text); },
    scrollToEnd(element) { if (element) element.scrollTop = element.scrollHeight; },
};
