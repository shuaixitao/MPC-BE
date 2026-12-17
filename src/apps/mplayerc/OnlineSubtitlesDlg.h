/*
 * (C) 2026 see Authors.txt
 *
 * This file is part of MPC-BE.
 *
 * MPC-BE is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * MPC-BE is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#pragma once

#include <afxwin.h>
#include <afxcmn.h>
#include <memory>
#include <mutex>
#include <vector>

// Online subtitle search (Assrt / SubDL) dialog.
//
// The dialog only searches and downloads subtitle files; loading them into
// the player is done by CMainFrame (LoadSubtitle/SetSubtitle) after DoModal
// returns IDOK, using m_downloadedFiles.

struct OnlineSubtitleItem
{
	CStringW source;      // L"Assrt" or L"SubDL"
	CStringW title;       // display name
	CStringW language;    // display language info
	CStringW format;      // display format info
	CStringW info;        // extra display info (release site, date, ...)
	CStringW id;          // Assrt subtitle id (empty for SubDL)
	// Directly downloadable files, when already known from the search
	// result (SubDL unpack_files). For Assrt these are resolved from the
	// detail API at download time.
	struct File {
		CStringW name;
		CStringW url;
		CStringW headers; // extra HTTP headers, may be empty
		int season = -1;
		int episode = -1;
	};
	std::vector<File> files;
};

struct OnlineSubtitleParsedName
{
	CStringW query;     // suggested search query (title + SxxEyy for TV)
	CStringW titleOnly; // title without the episode tag
	int season = -1;
	int episode = -1;
	int year = 0;
};

class COnlineSubtitlesDlg : public CDialog
{
	DECLARE_DYNAMIC(COnlineSubtitlesDlg)

public:
	COnlineSubtitlesDlg(const CStringW& videoPath, CWnd* pParent = nullptr);
	virtual ~COnlineSubtitlesDlg();

	enum { IDD = IDD_SUBTITLEDL_DLG };

	// Filled on successful download; the caller loads these files.
	std::vector<CStringW> m_downloadedFiles;

protected:
	virtual void DoDataExchange(CDataExchange* pDX);
	virtual BOOL OnInitDialog();
	virtual void OnOK();
	virtual void OnCancel();
	virtual BOOL PreTranslateMessage(MSG* pMsg);

	DECLARE_MESSAGE_MAP()

	afx_msg void OnBnClickedSearch();
	afx_msg void OnBnClickedDownload();
	afx_msg void OnNMDblclkList(NMHDR* pNMHDR, LRESULT* pResult);
	afx_msg void OnSize(UINT nType, int cx, int cy);
	afx_msg void OnGetMinMaxInfo(MINMAXINFO* lpMMI);
	afx_msg LRESULT OnSearchDone(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnDownloadDone(WPARAM wParam, LPARAM lParam);

private:
	void SetBusy(bool busy, const CStringW& status = CStringW());
	void AdjustTitleColumn();
	void StartSearch();
	void StartDownload(int index);
	void PopulateList();

	CStringW m_videoPath;
	OnlineSubtitleParsedName m_parsed;
	std::vector<OnlineSubtitleItem> m_items;
	bool m_busy = false;
	int m_generation = 0;

	// Initial layout, for resizing (delta-based).
	struct CtrlLayout { int id; CRect rect; int flags; };
	std::vector<CtrlLayout> m_layout;
	CSize m_initClient = CSize(0, 0);
	CSize m_initWindow = CSize(0, 0);

	CEdit m_editQuery;
	CComboBox m_cbSource;
	CListCtrl m_list;
	CStatic m_status;

	// Shared with worker threads so they never touch a destroyed dialog.
	struct SharedState {
		std::mutex mutex;
		HWND hwnd = nullptr;
		bool alive = true;
	};
	std::shared_ptr<SharedState> m_shared;
};
