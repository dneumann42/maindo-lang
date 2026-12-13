;;; owl-mode.el --- Major mode for owl  -*- lexical-binding: t; -*-

;;; Commentary:

;; Editing support for owl source files, and live evaluation in a
;; running program through its HTTP REPL. Code from a module's file is
;; evaluated in that module, so a definition replaces the module's own:
;;
;;   C-c C-c, C-M-x  evaluate the top-level form at point
;;   C-c C-r         evaluate the region
;;   C-c C-k         save the file and reload its module
;;   C-c :           evaluate code read from the minibuffer in the module
;;   C-c C-p         choose the REPL port (`owl-repl-port')
;;   C-c C-z         show the log of evaluations

;;; Code:

(require 'prog-mode)
(require 'pulse)
(require 'subr-x)

(defgroup owl nil
  "Editing owl source."
  :group 'languages)

(defface owl-type-face
  '((t :inherit font-lock-type-face :height 0.85))
  "Face for owl type names and type operators."
  :group 'owl)

(defcustom owl-indent-offset 4
  "Number of columns to indent an owl block."
  :type 'natnum)

(defcustom owl-format-on-save t
  "Format owl buffers before saving."
  :type 'boolean)

(defcustom owl-executable nil
  "Path or command name for the owl CLI.
When nil, look next to this mode, then on `exec-path'."
  :type '(choice (const :tag "Find automatically" nil) string))

(defconst owl--mode-directory
  (file-name-directory (or load-file-name buffer-file-name)))

(defun owl--formatter-executable ()
  (or (and owl-executable (executable-find owl-executable))
      (and (not owl-executable)
           (let ((local (expand-file-name "bin/owl" owl--mode-directory)))
             (if (file-executable-p local) local (executable-find "owl"))))
      (user-error "Cannot find the owl executable")))

(defun owl-format-buffer ()
  "Replace the current buffer with its formatted owl source."
  (interactive)
  (let ((executable (owl--formatter-executable))
        (output (generate-new-buffer " *owl format*"))
        (errors (make-temp-file "owl-format-"))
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
              (user-error "owl formatting failed: %s"
                          (with-temp-buffer
                            (insert-file-contents errors)
                            (string-trim (buffer-string)))))
            (atomic-change-group
              ;; Pass a function returning the replacement buffer for
              ;; compatibility with Emacs 30.
              (if (fboundp 'replace-region-contents)
                  (replace-region-contents (point-min) (point-max) (lambda () output))
                (with-suppressed-warnings ((obsolete replace-buffer-contents))
                  (replace-buffer-contents output))))))
      (kill-buffer output)
      (delete-file errors))))

(defun owl--format-before-save ()
  (when owl-format-on-save
    (condition-case err
        (owl-format-buffer)
      (error (display-warning 'owl (error-message-string err))))))

(defvar owl-mode-syntax-table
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
  "Syntax table for owl.")

(defconst owl--definition-regexp
  "^[ \t]*(?\\(command\\|fun\\|generic\\)[ \t]+\\(\\(?:\\sw\\|\\s_\\)+\\)"
  "Match a definition's kind and name.")

(defconst owl--type-name-regexp
  "\\_<[A-Z]\\(?:\\sw\\|\\s_\\)*\\_>"
  "Match a capitalized owl type name.")

(defun owl--match-type-operator (limit)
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
                                 (looking-at-p owl--type-name-regexp)))
                         (eq (char-before) ?\())))))))
    found))

(defconst owl--font-lock-keywords
  `((,owl--type-name-regexp (0 'owl-type-face))
    (owl--match-type-operator (0 'owl-type-face))
    (,owl--definition-regexp
     (1 font-lock-keyword-face)
     (2 font-lock-function-name-face))
    (,(regexp-opt '("command" "fun" "generic" "method" "struct" "class"
                    "lambda" "do" "when" "while" "if" "else"
                    "each-syntax" "return" "quote" "eval" "and" "or") 'symbols)
     . font-lock-keyword-face)
    (,(regexp-opt '("nothing" "true" "false") 'symbols) . font-lock-constant-face)
    ("\\(?:^\\|[ \t([{,]\\)\\([+-]?[0-9]+\\(?:\\.[0-9]+\\)?\\)\\_>"
     1 font-lock-constant-face)
    (,(regexp-opt '(":=" "=" "==" ":" "@@=" "+=" "-=" "*=" "/=") 'symbols)
     . font-lock-keyword-face)
    ("\\(?:^\\|[ \t]\\)\\(\\^\\)\\(?:$\\|[ \t]\\)"
     1 font-lock-keyword-face)
    ;; #params { body } is a lambda when # starts a term.
    ("\\(?:^\\|[ \t([{,`]\\)\\(#\\)" 1 font-lock-keyword-face)))

(defun owl-indent-line ()
  "Indent the current owl line relative to its enclosing form."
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
                (+ (current-indentation) (if closing 0 owl-indent-offset)))
               (t 0))))))
    (indent-line-to indentation)
    (when (> point-offset 0)
      (move-to-column (+ indentation point-offset)))))

;;; Live evaluation

;; Send code to the HTTP REPL of a running owl program.  The simplest
;; way is to run the program with a listener on `owl-repl-port':
;;
;;   owl -r main.owl --repl-port 8788
;;
;; A program can also start its own listener (see `start-http-repl'); then
;; start a terminal REPL that evaluates in it and listens for Emacs:
;;
;;   owl --connect PROGRAM-PORT --repl-port 8788
;;
;; Input from Emacs appears in that REPL's transcript.  Setting
;; `owl-repl-port' to the program's own port also works.
;;
;; A definition evaluated from a module's file replaces that module's
;; definition in the running program: calls, saved function values and
;; methods all use the new one.

(defcustom owl-repl-port 8788
  "Loopback port of the owl HTTP REPL that receives evaluated code."
  :type 'natnum)

(defconst owl--eval-buffer-name "*owl-eval*")

(defun owl-buffer-module ()
  "Return the module name of the current buffer's file, or nil."
  (when buffer-file-name
    (let ((base (file-name-base buffer-file-name)))
      (unless (string-empty-p base)
        (concat (upcase (substring base 0 1)) (substring base 1))))))

(defun owl--credential-file (port)
  (format "/tmp/owl-repl-%d/%d.authorization" (user-uid) port))

(defun owl--authorization (port)
  "Return the Authorization header line published for PORT."
  (let ((file (owl--credential-file port)))
    (unless (file-readable-p file)
      (user-error "No owl REPL on port %d; run `owl -r FILE --repl-port %d'"
                  port port))
    (with-temp-buffer
      (insert-file-contents file)
      (let ((line (string-trim (buffer-string))))
        (unless (string-prefix-p "Authorization: Bearer " line)
          (user-error "Malformed owl REPL credentials in %s" file))
        line))))

(defun owl--log (source text success)
  "Record SOURCE and its result TEXT in the evaluation buffer."
  (let ((buffer (get-buffer-create owl--eval-buffer-name)))
    (with-current-buffer buffer
      (let ((inhibit-read-only t))
        (goto-char (point-max))
        (unless (bobp) (insert "\n"))
        (insert (propertize (concat ">> " (string-trim-right source) "\n")
                            'face 'font-lock-comment-face))
        (insert (if success text (propertize text 'face 'error)))
        (unless (string-suffix-p "\n" text) (insert "\n")))
      (special-mode)
      (goto-char (point-max)))
    (dolist (window (get-buffer-window-list buffer nil t))
      (set-window-point window (point-max)))
    buffer))

(defun owl--report (source status body)
  (let* ((success (= status 200))
         (text (string-trim-right body))
         (buffer (owl--log source body success)))
    (cond
     ((not success)
      (display-buffer buffer)
      (message "owl: %s" (car (split-string text "\n"))))
     ((string-match-p "\n" text)
      (display-buffer buffer)
      (message "=> %s" (car (last (split-string text "\n")))))
     (t (message "=> %s" text)))))

(defun owl--finish (process)
  (let ((source (process-get process 'owl-source)))
    (with-current-buffer (process-buffer process)
      (goto-char (point-min))
      (if (not (looking-at "HTTP/1\\.[01] \\([0-9]+\\)"))
          (message "owl: no reply from the REPL on port %s"
                   (process-get process 'owl-port))
        (let ((status (string-to-number (match-string 1))))
          (when (search-forward "\r\n\r\n" nil t)
            (let ((body (decode-coding-string
                         (buffer-substring-no-properties (point) (point-max)) 'utf-8)))
              (owl--report source status body))))))
    (kill-buffer (process-buffer process))))

(defun owl--sentinel (process _event)
  (unless (process-live-p process)
    (when (buffer-live-p (process-buffer process))
      (owl--finish process))))

(defun owl-eval-string (source)
  "Send SOURCE to the owl REPL on `owl-repl-port'."
  (let* ((port owl-repl-port)
         (authorization (owl--authorization port))
         (body (encode-coding-string source 'utf-8))
         (process
          (condition-case err
              (make-network-process
               :name "owl-eval" :host "127.0.0.1" :service port
               :buffer (generate-new-buffer " *owl-eval-reply*")
               :coding 'binary :noquery t
               :sentinel #'owl--sentinel)
            (file-error
             (user-error "Cannot connect to the owl REPL on port %d: %s"
                         port (error-message-string err))))))
    (process-put process 'owl-source source)
    (process-put process 'owl-port port)
    (process-send-string
     process
     (concat "POST /eval HTTP/1.1\r\n"
             (format "Host: 127.0.0.1:%d\r\n" port)
             authorization "\r\n"
             "Content-Type: text/plain; charset=utf-8\r\n"
             (format "Content-Length: %d\r\n" (string-bytes body))
             "Connection: close\r\n\r\n"
             body))
    process))

(defun owl--top-level-start-p ()
  "Return non-nil when the line at point begins a top-level form."
  (save-excursion
    (beginning-of-line)
    (and (looking-at-p "[^ \t\n;)}]")
         (let ((state (syntax-ppss)))
           (and (= (car state) 0) (not (nth 3 state)) (not (nth 4 state))))
         (or (bobp)
             (progn (forward-line -1)
                    (end-of-line)
                    (not (eq (char-before) ?\\)))))))

(defun owl-top-level-bounds ()
  "Return the bounds of the top-level form at or before point."
  (save-excursion
    (beginning-of-line)
    (while (and (not (bobp)) (not (owl--top-level-start-p)))
      (forward-line -1))
    (unless (owl--top-level-start-p)
      (user-error "No top-level form at point"))
    (let ((start (point)))
      (forward-line 1)
      (while (and (not (eobp)) (not (owl--top-level-start-p)))
        (forward-line 1))
      (while (and (> (point) start)
                  (save-excursion
                    (forward-line -1)
                    (looking-at-p "[ \t]*\\(?:;.*\\)?$")))
        (forward-line -1))
      (skip-chars-backward " \t\n")
      (cons start (max start (point))))))

(defun owl--eval-region (start end)
  "Evaluate the text from START to END in the buffer's module."
  (pulse-momentary-highlight-region start end)
  (let ((source (buffer-substring-no-properties start end))
        (module (owl-buffer-module)))
    (owl-eval-string (if module (concat "in-module " module "\n" source) source))))

(defun owl-eval-top-level-form ()
  "Evaluate the top-level form at point in the buffer's module.
A definition replaces the module's definition in the running program."
  (interactive)
  (let ((bounds (owl-top-level-bounds)))
    (owl--eval-region (car bounds) (cdr bounds))))

(defun owl-eval-region (start end)
  "Evaluate the region from START to END in the buffer's module."
  (interactive "r")
  (owl--eval-region start end))

(defun owl-eval-expression (source)
  "Read SOURCE in the minibuffer and evaluate it in the buffer's module."
  (interactive (list (read-string (format "Eval in %s: " (or (owl-buffer-module) "the REPL")))))
  (let ((module (owl-buffer-module)))
    (owl-eval-string (if module (concat "in-module " module "\n" source) source))))

(defun owl-reload-module ()
  "Save the buffer and reload its module in the running program.
The module's top level runs again, so its values start over."
  (interactive)
  (let ((module (or (owl-buffer-module) (user-error "This buffer has no module file"))))
    (save-buffer)
    (owl-eval-string (concat "reload " module))))

(defun owl-connect (port)
  "Send evaluations to the owl HTTP REPL on loopback PORT."
  (interactive
   (list (read-number "owl REPL port: " owl-repl-port)))
  (setq owl-repl-port port)
  (owl--authorization port)
  (message "owl evaluation goes to 127.0.0.1:%d" port))

(defun owl-show-eval-buffer ()
  "Show the log of evaluated code and results."
  (interactive)
  (display-buffer (get-buffer-create owl--eval-buffer-name)))

(defvar-keymap owl-mode-map
  "C-c C-c" #'owl-eval-top-level-form
  "C-M-x" #'owl-eval-top-level-form
  "C-c C-r" #'owl-eval-region
  "C-c C-k" #'owl-reload-module
  "C-c :" #'owl-eval-expression
  "C-c C-p" #'owl-connect
  "C-c C-z" #'owl-show-eval-buffer)

;;;###autoload
(define-derived-mode owl-mode prog-mode "owl"
  "Major mode for owl programs."
  :syntax-table owl-mode-syntax-table
  (setq-local font-lock-defaults '(owl--font-lock-keywords))
  (setq-local comment-start "; ")
  (setq-local comment-start-skip ";+[ \t]*")
  (setq-local indent-line-function #'owl-indent-line)
  (setq-local indent-tabs-mode nil)
  (add-hook 'before-save-hook #'owl--format-before-save nil t)
  (setq-local imenu-generic-expression
              `((nil ,owl--definition-regexp 2))))

;;;###autoload
(add-to-list 'auto-mode-alist '("\\.owl\\'" . owl-mode))

(provide 'owl-mode)

;;; owl-mode.el ends here
