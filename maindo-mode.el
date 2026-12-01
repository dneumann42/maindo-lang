;;; maindo-mode.el --- Major mode for Maindo  -*- lexical-binding: t; -*-

;;; Commentary:

;; Editing support for Maindo source files.

;;; Code:

(require 'prog-mode)
(require 'subr-x)

(defgroup maindo nil
  "Editing Maindo source."
  :group 'languages)

(defface maindo-type-face
  '((t :inherit font-lock-type-face :height 0.85))
  "Face for Maindo type names and type operators."
  :group 'maindo)

(defcustom maindo-indent-offset 4
  "Number of columns to indent a Maindo block."
  :type 'natnum)

(defcustom maindo-format-on-save t
  "Format Maindo buffers before saving."
  :type 'boolean)

(defcustom maindo-executable nil
  "Path or command name for the Maindo CLI.
When nil, look next to this mode, then on `exec-path'."
  :type '(choice (const :tag "Find automatically" nil) string))

(defconst maindo--mode-directory
  (file-name-directory (or load-file-name buffer-file-name)))

(defun maindo--formatter-executable ()
  (or (and maindo-executable (executable-find maindo-executable))
      (and (not maindo-executable)
           (let ((local (expand-file-name "bin/maindo" maindo--mode-directory)))
             (if (file-executable-p local) local (executable-find "maindo"))))
      (user-error "Cannot find the Maindo executable")))

(defun maindo-format-buffer ()
  "Replace the current buffer with its formatted Maindo source."
  (interactive)
  (let ((executable (maindo--formatter-executable))
        (output (generate-new-buffer " *maindo format*"))
        (errors (make-temp-file "maindo-format-"))
        (coding-system-for-read 'utf-8-unix)
        (coding-system-for-write 'utf-8-unix))
    (unwind-protect
        (save-restriction
          (widen)
          (let ((status (call-process-region (point-min) (point-max)
                                             executable nil
                                             (list output errors) nil
                                             "--format" "-")))
            (unless (equal status 0)
              (user-error "Maindo formatting failed: %s"
                          (with-temp-buffer
                            (insert-file-contents errors)
                            (string-trim (buffer-string)))))
            (atomic-change-group
              (if (fboundp 'replace-region-contents)
                  (replace-region-contents (point-min) (point-max) output)
                (with-suppressed-warnings ((obsolete replace-buffer-contents))
                  (replace-buffer-contents output))))))
      (kill-buffer output)
      (delete-file errors))))

(defun maindo--format-before-save ()
  (when maindo-format-on-save
    (condition-case err
        (maindo-format-buffer)
      (error (display-warning 'maindo (error-message-string err))))))

(defvar maindo-mode-syntax-table
  (let ((table (make-syntax-table)))
    (dolist (char '(?+ ?- ?* ?/ ?= ?@ ?< ?> ?: ?! ?? ?_ ?& ?|))
      (modify-syntax-entry char "_" table))
    (dolist (char '(?. ?, ?^))
      (modify-syntax-entry char "." table))
    (modify-syntax-entry ?' "'" table)
    (modify-syntax-entry ?\; "<" table)
    (modify-syntax-entry ?\n ">" table)
    (modify-syntax-entry ?\r ">" table)
    (modify-syntax-entry ?\" "\"" table)
    (modify-syntax-entry ?\\ "\\" table)
    (modify-syntax-entry ?\( "()" table)
    (modify-syntax-entry ?\) ")(" table)
    (modify-syntax-entry ?\[ "(]" table)
    (modify-syntax-entry ?\] ")[" table)
    (modify-syntax-entry ?{ "(}" table)
    (modify-syntax-entry ?} "){" table)
    table)
  "Syntax table for Maindo.")

(defconst maindo--definition-regexp
  "^[ \t]*(?\\(command\\|fun\\|generic\\)[ \t]+\\(\\(?:\\sw\\|\\s_\\)+\\)"
  "Match a definition's kind and name.")

(defconst maindo--type-name-regexp
  "\\_<[A-Z]\\(?:\\sw\\|\\s_\\)*\\_>"
  "Match a capitalized Maindo type name.")

(defun maindo--match-type-operator (limit)
  "Find the next type operator before LIMIT."
  (let (found)
    (while (and (not found) (re-search-forward "\\_<\\(?:->\\|[&|]\\)\\_>" limit t))
      (setq found
            (save-match-data
              (let ((start (match-beginning 0))
                    (arrow (equal (match-string-no-properties 0) "->"))
                    (case-fold-search nil))
                (and (save-excursion
                       (skip-chars-forward " \t\r\n")
                       (looking-at-p "[(A-Z]"))
                     (save-excursion
                       (goto-char start)
                       (skip-chars-backward " \t\r\n")
                       (if arrow
                           (or (memq (char-before) '(?\( ?\)))
                               (progn
                                 (skip-syntax-backward "w_")
                                 (looking-at-p maindo--type-name-regexp)))
                         (eq (char-before) ?\())))))))
    found))

(defconst maindo--font-lock-keywords
  `((,maindo--type-name-regexp (0 'maindo-type-face))
    (maindo--match-type-operator (0 'maindo-type-face))
    (,maindo--definition-regexp
     (1 font-lock-keyword-face)
     (2 font-lock-function-name-face))
    (,(regexp-opt '("command" "fun" "generic" "method" "struct" "class"
                    "lambda" "do" "when" "while" "if" "else"
                    "each-syntax" "return" "quote" "eval" "and" "or") 'symbols)
     . font-lock-keyword-face)
    (,(regexp-opt '("nothing" "true" "false") 'symbols) . font-lock-constant-face)
    ("\\(?:^\\|[ \t([{,]\\)\\([+-]?[0-9]+\\(?:\\.[0-9]+\\)?\\)\\_>"
     1 font-lock-constant-face)
    ("\\(?:^\\|[ \t]\\)\\(\\^\\|:=\\|=\\)\\(?:$\\|[ \t]\\)"
     1 font-lock-keyword-face)))

(defun maindo-indent-line ()
  "Indent the current Maindo line relative to its enclosing form."
  (interactive)
  (let* ((point-offset (- (current-column) (current-indentation)))
         (indentation
          (save-excursion
            (back-to-indentation)
            (let* ((state (syntax-ppss))
                   (opener (nth 1 state))
                   (closing (looking-at-p "[])}]")))
              (cond
               ((nth 3 state) (current-indentation))
               (opener
                (goto-char opener)
                (+ (current-indentation) (if closing 0 maindo-indent-offset)))
               (t 0))))))
    (indent-line-to indentation)
    (when (> point-offset 0)
      (move-to-column (+ indentation point-offset)))))

;;;###autoload
(define-derived-mode maindo-mode prog-mode "Maindo"
  "Major mode for Maindo programs."
  :syntax-table maindo-mode-syntax-table
  (setq-local font-lock-defaults '(maindo--font-lock-keywords))
  (setq-local comment-start "; ")
  (setq-local comment-start-skip ";+[ \t]*")
  (setq-local indent-line-function #'maindo-indent-line)
  (setq-local indent-tabs-mode nil)
  (add-hook 'before-save-hook #'maindo--format-before-save nil t)
  (setq-local imenu-generic-expression
              `((nil ,maindo--definition-regexp 2))))

;;;###autoload
(add-to-list 'auto-mode-alist '("\\.maindo\\'" . maindo-mode))

(provide 'maindo-mode)

;;; maindo-mode.el ends here
