;;; maindo-mode.el --- Major mode for Maindo  -*- lexical-binding: t; -*-

;;; Commentary:

;; Editing support for Maindo source files, and live evaluation in a
;; running program through its HTTP REPL. Code from a module's file is
;; evaluated in that module, so a definition replaces the module's own:
;;
;;   C-c C-c, C-M-x  evaluate the top-level form at point
;;   C-c C-r         evaluate the region
;;   C-c C-k         save the file and reload its module
;;   C-c :           evaluate code read from the minibuffer in the module
;;   C-c C-p         choose the REPL port (`maindo-repl-port')
;;   C-c C-z         show the log of evaluations

;;; Code:

(require 'prog-mode)
(require 'pulse)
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
              ;; Emacs 30 wants a function returning the replacement; later
              ;; versions also take one, so pass that rather than the buffer.
              (if (fboundp 'replace-region-contents)
                  (replace-region-contents (point-min) (point-max) (lambda () output))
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
     1 font-lock-keyword-face)
    ;; #params { body } is a lambda when # starts a term.
    ("\\(?:^\\|[ \t([{,`]\\)\\(#\\)" 1 font-lock-keyword-face)))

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

;;; Live evaluation

;; Send code to the HTTP REPL of a running Maindo program.  The simplest
;; way is to run the program with a listener on `maindo-repl-port':
;;
;;   maindo -r main.maindo --repl-port 8788
;;
;; A program can also start its own listener (see `start-http-repl'); then
;; start a terminal REPL that evaluates in it and listens for Emacs:
;;
;;   maindo --connect PROGRAM-PORT --repl-port 8788
;;
;; Input from Emacs appears in that REPL's transcript.  Setting
;; `maindo-repl-port' to the program's own port also works.
;;
;; A definition evaluated from a module's file replaces that module's
;; definition in the running program: calls, saved function values and
;; methods all use the new one.

(defcustom maindo-repl-port 8788
  "Loopback port of the Maindo HTTP REPL that receives evaluated code."
  :type 'natnum)

(defconst maindo--eval-buffer-name "*maindo-eval*")

(defun maindo-buffer-module ()
  "Return the module name of the current buffer's file, or nil."
  (when buffer-file-name
    (let ((base (file-name-base buffer-file-name)))
      (unless (string-empty-p base)
        (concat (upcase (substring base 0 1)) (substring base 1))))))

(defun maindo--credential-file (port)
  (format "/tmp/maindo-repl-%d/%d.authorization" (user-uid) port))

(defun maindo--authorization (port)
  "Return the Authorization header line published for PORT."
  (let ((file (maindo--credential-file port)))
    (unless (file-readable-p file)
      (user-error "No Maindo REPL on port %d; run `maindo -r FILE --repl-port %d'"
                  port port))
    (with-temp-buffer
      (insert-file-contents file)
      (let ((line (string-trim (buffer-string))))
        (unless (string-prefix-p "Authorization: Bearer " line)
          (user-error "Malformed Maindo REPL credentials in %s" file))
        line))))

(defun maindo--log (source text success)
  "Record SOURCE and its result TEXT in the evaluation buffer."
  (let ((buffer (get-buffer-create maindo--eval-buffer-name)))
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

(defun maindo--report (source status body)
  (let* ((success (= status 200))
         (text (string-trim-right body))
         (buffer (maindo--log source body success)))
    (cond
     ((not success)
      (display-buffer buffer)
      (message "Maindo: %s" (car (split-string text "\n"))))
     ((string-match-p "\n" text)
      (display-buffer buffer)
      (message "=> %s" (car (last (split-string text "\n")))))
     (t (message "=> %s" text)))))

(defun maindo--finish (process)
  (let ((source (process-get process 'maindo-source)))
    (with-current-buffer (process-buffer process)
      (goto-char (point-min))
      (if (not (looking-at "HTTP/1\\.[01] \\([0-9]+\\)"))
          (message "Maindo: no reply from the REPL on port %s"
                   (process-get process 'maindo-port))
        (let ((status (string-to-number (match-string 1))))
          (when (search-forward "\r\n\r\n" nil t)
            (let ((body (decode-coding-string
                         (buffer-substring-no-properties (point) (point-max)) 'utf-8)))
              (maindo--report source status body))))))
    (kill-buffer (process-buffer process))))

(defun maindo--sentinel (process _event)
  (unless (process-live-p process)
    (when (buffer-live-p (process-buffer process))
      (maindo--finish process))))

(defun maindo-eval-string (source)
  "Send SOURCE to the Maindo REPL on `maindo-repl-port'."
  (let* ((port maindo-repl-port)
         (authorization (maindo--authorization port))
         (body (encode-coding-string source 'utf-8))
         (process
          (condition-case err
              (make-network-process
               :name "maindo-eval" :host "127.0.0.1" :service port
               :buffer (generate-new-buffer " *maindo-eval-reply*")
               :coding 'binary :noquery t
               :sentinel #'maindo--sentinel)
            (file-error
             (user-error "Cannot connect to the Maindo REPL on port %d: %s"
                         port (error-message-string err))))))
    (process-put process 'maindo-source source)
    (process-put process 'maindo-port port)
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

(defun maindo--top-level-start-p ()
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

(defun maindo-top-level-bounds ()
  "Return the bounds of the top-level form at or before point."
  (save-excursion
    (beginning-of-line)
    (while (and (not (bobp)) (not (maindo--top-level-start-p)))
      (forward-line -1))
    (unless (maindo--top-level-start-p)
      (user-error "No top-level form at point"))
    (let ((start (point)))
      (forward-line 1)
      (while (and (not (eobp)) (not (maindo--top-level-start-p)))
        (forward-line 1))
      (while (and (> (point) start)
                  (save-excursion
                    (forward-line -1)
                    (looking-at-p "[ \t]*\\(?:;.*\\)?$")))
        (forward-line -1))
      (skip-chars-backward " \t\n")
      (cons start (max start (point))))))

(defun maindo--eval-region (start end)
  "Evaluate the text from START to END in the buffer's module."
  (pulse-momentary-highlight-region start end)
  (let ((source (buffer-substring-no-properties start end))
        (module (maindo-buffer-module)))
    (maindo-eval-string (if module (concat "in-module " module "\n" source) source))))

(defun maindo-eval-top-level-form ()
  "Evaluate the top-level form at point in the buffer's module.
A definition replaces the module's definition in the running program."
  (interactive)
  (let ((bounds (maindo-top-level-bounds)))
    (maindo--eval-region (car bounds) (cdr bounds))))

(defun maindo-eval-region (start end)
  "Evaluate the region from START to END in the buffer's module."
  (interactive "r")
  (maindo--eval-region start end))

(defun maindo-eval-expression (source)
  "Read SOURCE in the minibuffer and evaluate it in the buffer's module."
  (interactive (list (read-string (format "Eval in %s: " (or (maindo-buffer-module) "the REPL")))))
  (let ((module (maindo-buffer-module)))
    (maindo-eval-string (if module (concat "in-module " module "\n" source) source))))

(defun maindo-reload-module ()
  "Save the buffer and reload its module in the running program.
The module's top level runs again, so its values start over."
  (interactive)
  (let ((module (or (maindo-buffer-module) (user-error "This buffer has no module file"))))
    (save-buffer)
    (maindo-eval-string (concat "reload " module))))

(defun maindo-connect (port)
  "Send evaluations to the Maindo HTTP REPL on loopback PORT."
  (interactive
   (list (read-number "Maindo REPL port: " maindo-repl-port)))
  (setq maindo-repl-port port)
  (maindo--authorization port)
  (message "Maindo evaluation goes to 127.0.0.1:%d" port))

(defun maindo-show-eval-buffer ()
  "Show the log of evaluated code and results."
  (interactive)
  (display-buffer (get-buffer-create maindo--eval-buffer-name)))

(defvar-keymap maindo-mode-map
  "C-c C-c" #'maindo-eval-top-level-form
  "C-M-x" #'maindo-eval-top-level-form
  "C-c C-r" #'maindo-eval-region
  "C-c C-k" #'maindo-reload-module
  "C-c :" #'maindo-eval-expression
  "C-c C-p" #'maindo-connect
  "C-c C-z" #'maindo-show-eval-buffer)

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
