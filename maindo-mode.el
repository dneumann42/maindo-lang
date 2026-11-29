;;; maindo-mode.el --- Major mode for Maindo  -*- lexical-binding: t; -*-

;;; Commentary:

;; Editing support for Maindo source files.

;;; Code:

(require 'prog-mode)

(defgroup maindo nil
  "Editing Maindo source."
  :group 'languages)

(defcustom maindo-indent-offset 4
  "Number of columns to indent a Maindo block."
  :type 'natnum)

(defvar maindo-mode-syntax-table
  (let ((table (make-syntax-table)))
    (dolist (char '(?+ ?- ?* ?/ ?= ?@ ?< ?> ?: ?! ?? ?_))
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
  "^[ \t]*(?\\(command\\|fun\\)[ \t]+\\(\\(?:\\sw\\|\\s_\\)+\\)"
  "Match a definition's kind and name.")

(defconst maindo--font-lock-keywords
  `((,maindo--definition-regexp
     (1 font-lock-keyword-face)
     (2 font-lock-function-name-face))
    (,(regexp-opt '("command" "fun" "lambda" "do" "when" "while" "if" "else"
                    "each-syntax" "return" "quote" "eval" "and" "or") 'symbols)
     . font-lock-keyword-face)
    (,(regexp-opt '("nothing" "true" "false") 'symbols) . font-lock-constant-face)
    ("\\(?:^\\|[ \t([{,]\\)\\([+-]?[0-9]+\\(?:\\.[0-9]+\\)?\\)\\_>"
     1 font-lock-constant-face)
    ("\\(?:^\\|[ \t]\\)\\(\\^\\|:=\\|::\\)\\(?:$\\|[ \t]\\)"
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
  (setq-local imenu-generic-expression
              `((nil ,maindo--definition-regexp 2))))

;;;###autoload
(add-to-list 'auto-mode-alist '("\\.maindo\\'" . maindo-mode))

(provide 'maindo-mode)

;;; maindo-mode.el ends here
