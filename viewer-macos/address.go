package main

import (
	"errors"
	"net/url"
	"strings"
)

// parseAddress checks a link that the user typed or pasted.
func parseAddress(s string) (*url.URL, error) {
	s = strings.TrimSpace(s)
	if s == "" {
		return nil, errors.New("The address is empty.")
	}
	if !strings.Contains(s, "://") {
		s = "https://" + s
	}
	u, err := url.Parse(s)
	if err != nil || u.Hostname() == "" {
		return nil, errors.New("This is not a valid link.") // err can contain the token
	}
	if u.Scheme != "http" && u.Scheme != "https" {
		return nil, errors.New("The link must start with http:// or https://.")
	}
	return u, nil
}

// staysInApp tells if a page can open in the window that has access to the clipboard and the keys.
func staysInApp(target string, home *url.URL) bool {
	if target == "" || strings.HasPrefix(target, "about:") {
		return true
	}
	u, err := url.Parse(strings.TrimPrefix(target, "blob:"))
	return err == nil && home != nil && (u.Scheme == "http" || u.Scheme == "https") &&
		strings.EqualFold(u.Hostname(), home.Hostname())
}

func isWebLink(target string) bool {
	return strings.HasPrefix(target, "https://") || strings.HasPrefix(target, "http://")
}
