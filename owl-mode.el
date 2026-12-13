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
(require 'jit-lock)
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

;;; Parenthesis depth highlighting

;; Tint each nested group by depth so grouping is visible at a
;; glance.  By default only "(" groups are tinted (see
;; `owl-paren-depth-brackets' for also tinting "[" and "{"): each
;; "(" and its match gets the face for its depth, the bracket
;; itself in the depth's strong color and everything between the
;; brackets on a faint tint of the same color.  A nested group
;; replaces its parent's tint (inner overlays have higher
;; priority), so each stretch of text shows the color of its
;; innermost enclosing group.  Eight colors cycle.  Brackets
;; inside strings and comments are ignored.

(defcustom owl-highlight-paren-depths t
  "Tint nested bracketed groups by depth in owl buffers.
When non-nil, `owl-mode' enables `owl-paren-depth-mode'."
  :type 'boolean
  :group 'owl)

(defun owl--paren-depth-refresh-buffers ()
  "Re-tint every buffer that has `owl-paren-depth-mode' on."
  (dolist (buffer (buffer-list))
    (with-current-buffer buffer
      (when (bound-and-true-p owl-paren-depth-mode)
        (owl--paren-depth-fontify (point-min) (point-max))))))

(defun owl--paren-depth-brackets-setter (variable value)
  "Set VARIABLE to VALUE and re-tint buffers with the new setting."
  (set-default variable value)
  (owl--paren-depth-refresh-buffers))

(defcustom owl-paren-depth-brackets 'parens
  "Which bracketed groups `owl-paren-depth-mode' tints by depth.
With `parens', only (...) expressions are tinted, inline with
the depth of their enclosing parentheses; [] and {} count as
plain text.  With `all', lists and blocks are tinted too, and
every kind of bracket counts toward the depth."
  :type '(choice (const :tag "Parentheses only: ()" parens)
                 (const :tag "All brackets: (), [], {}" all))
  :set #'owl--paren-depth-brackets-setter
  :group 'owl)

(eval-and-compile
  (defconst owl--paren-depth-palette
    ;; Per depth, in spectrum order: dark-theme foreground,
    ;; dark-theme background, light-theme foreground, light-theme
    ;; background.  Each background is its foreground hue blended
    ;; 15% (dark) or 12% (light) over the usual theme background,
    ;; so the tint reads faint against either kind of theme.
    '(("#ff6b61" "#412b2a" "#c0392b" "#efdedd")
      ("#ff9f43" "#413325" "#b35c00" "#ede3d8")
      ("#e3c341" "#3d3825" "#8a6d00" "#e8e5d8")
      ("#6fce62" "#2c3a2a" "#2e7d32" "#dde7de")
      ("#3fc1c9" "#253839" "#0f766e" "#d9e6e5")
      ("#61afef" "#2a353f" "#2266cc" "#dce4f0")
      ("#b48ead" "#363035" "#7b3fb3" "#e6dfed")
      ("#e06c9f" "#3d2b33" "#c2187a" "#efdae6"))
    "Colors for the `owl-paren-depth-N-face' faces, indexed from 1."))

(defmacro owl--define-paren-depth-faces ()
  "Define a bracket face and a background face per palette depth."
  (let (forms (depth 0))
    (dolist (colors owl--paren-depth-palette (cons 'progn (nreverse forms)))
      (setq depth (1+ depth))
      (let ((dark-fg (nth 0 colors)) (dark-bg (nth 1 colors))
            (light-fg (nth 2 colors)) (light-bg (nth 3 colors)))
        (push
         `(defface ,(intern (format "owl-paren-depth-%d-face" depth))
            '((((class color) (background dark))
               :foreground ,dark-fg :background ,dark-bg)
              (((class color) (background light))
               :foreground ,light-fg :background ,light-bg)
              (t :foreground ,dark-fg :background ,dark-bg))
            ,(format "Face for brackets at parenthesis depth %d.
The foreground is the depth's color; the background is a faint tint of it."
                     depth)
            :group 'owl)
         forms)
        (push
         `(defface ,(intern (format "owl-paren-depth-%d-background-face" depth))
            '((((class color) (background dark)) :background ,dark-bg)
              (((class color) (background light)) :background ,light-bg)
              (t :background ,dark-bg))
            ,(format "Face for text inside brackets at parenthesis depth %d.
Only the background is set, to a faint tint of the depth's color, so the
enclosing group is visible without changing the text's own colors."
                     depth)
            :group 'owl)
         forms)))))

(owl--define-paren-depth-faces)

(defconst owl--paren-depth-faces
  (vconcat
   (mapcar (lambda (depth)
             (intern (format "owl-paren-depth-%d-face" depth)))
           (number-sequence 1 (length owl--paren-depth-palette))))
  "Faces for brackets, indexed by parenthesis depth from 1.")

(defconst owl--paren-depth-background-faces
  (vconcat
   (mapcar (lambda (depth)
             (intern (format "owl-paren-depth-%d-background-face" depth)))
           (number-sequence 1 (length owl--paren-depth-palette))))
  "Faces for text inside brackets, indexed by parenthesis depth from 1.")

(defun owl--paren-depth-face (faces depth)
  "Return the face in FACES for nesting DEPTH, cycling at the palette end."
  (aref faces (% (1- (max 1 depth)) (length faces))))

(defconst owl--paren-depth-pairs
  '((?\( . ?\)) (?\[ . ?\]) (?\{ . ?\}))
  "Grouping characters and their matches in owl buffers.")

(defun owl--paren-depth-active-pairs ()
  "Return the grouping pairs `owl-paren-depth-mode' currently tints."
  (if (eq owl-paren-depth-brackets 'all)
      owl--paren-depth-pairs
    (list (assq ?\( owl--paren-depth-pairs))))

(defun owl--paren-depth-active-depth (state)
  "Count the enclosing openers in STATE that are currently tinted.
STATE is a value from `syntax-ppss'; element 9 lists the
positions of the enclosing openers, outermost first."
  (let ((pairs (owl--paren-depth-active-pairs))
        (depth 0))
    (dolist (opener (nth 9 state) depth)
      (when (assq (char-after opener) pairs)
        (setq depth (1+ depth))))))

(defun owl--paren-depth--overlay (beg end face priority)
  "Make a parenthesis-depth overlay from BEG to END with FACE and PRIORITY."
  (let ((overlay (make-overlay beg end nil t)))
    (overlay-put overlay 'face face)
    (overlay-put overlay 'priority priority)
    (overlay-put overlay 'owl-paren-depth t)
    (overlay-put overlay 'evaporate t)
    overlay))

(defun owl--paren-depth-clear-region (beg end)
  "Delete parenthesis-depth overlays overlapping BEG to END."
  (dolist (overlay (overlays-in beg end))
    (when (overlay-get overlay 'owl-paren-depth)
      (delete-overlay overlay))))

(defun owl--paren-depth-expand-region (beg end)
  "Expand BEG to END so it starts and ends outside any group it cuts.
The start moves back to the outermost enclosing opener and the end
forward past its match, so depths computed inside are absolute and
every group the region touches is rebuilt whole."
  (let ((start beg) (limit end))
    (save-excursion
      (goto-char beg)
      (while (let ((opener (nth 1 (syntax-ppss))))
               (and opener (< opener (point))
                    (progn (goto-char opener) t))))
      (setq start (point)))
    (save-excursion
      (goto-char end)
      (let (outermost)
        (while (let ((opener (nth 1 (syntax-ppss))))
                 (and opener (< opener (point))
                      (progn (setq outermost opener)
                             (goto-char opener) t))))
        (when outermost
          (condition-case nil
              (forward-list 1)
            (error (goto-char (point-max))))
          (setq limit (max limit (point))))))
    (cons start limit)))

(defun owl--paren-depth-fontify (beg end)
  "Tint groups between BEG and END by nesting depth.
Called by Jit Lock; see `owl-paren-depth-mode'."
  (when (bound-and-true-p owl-paren-depth-mode)
    (save-match-data
      (let* ((bounds (owl--paren-depth-expand-region beg end))
             (start (car bounds))
             (limit (cdr bounds))
             (pairs (owl--paren-depth-active-pairs))
             (base-depth (owl--paren-depth-active-depth
                          (syntax-ppss start)))
             stack)
        (owl--paren-depth-clear-region start limit)
        (save-excursion
          (goto-char start)
          (while (re-search-forward
                      (if (eq owl-paren-depth-brackets 'all)
                          "[][(){}]"
                        "[()]")
                      limit t)
            (let* ((pos (match-beginning 0))
                   (next (match-end 0))
                   (char (char-after pos))
                   (state (syntax-ppss pos)))
              ;; `syntax-ppss' leaves point at POS; put it back so
              ;; the next search advances past this bracket.
              (goto-char next)
              (unless (or (nth 3 state) (nth 4 state))
                (cond
                 ((assq char pairs)
                  (let ((depth (+ base-depth (1+ (length stack)))))
                    (owl--paren-depth--overlay
                     pos (1+ pos)
                     (owl--paren-depth-face owl--paren-depth-faces depth)
                     (+ 1000 depth))
                    (push (cons pos depth) stack)))
                 (t
                  (let* ((top (car stack))
                         (opener-char (and top (char-after (car top))))
                         (expected (car (rassq char pairs))))
                    (if (eq opener-char expected)
                        (progn
                          (setq stack (cdr stack))
                          (let ((depth (cdr top)))
                            (owl--paren-depth--overlay
                             pos (1+ pos)
                             (owl--paren-depth-face owl--paren-depth-faces
                                                      depth)
                             (+ 1000 depth))
                            (when (> pos (1+ (car top)))
                              (owl--paren-depth--overlay
                               (1+ (car top)) pos
                               (owl--paren-depth-face
                                owl--paren-depth-background-faces depth)
                               depth))))
                      ;; Unmatched closer: color it by the depth it
                      ;; sits at, and leave the stack alone so a
                      ;; later match still pairs with its opener.
                      (let ((depth (max 1 (owl--paren-depth-active-depth
                                                   state))))
                        (owl--paren-depth--overlay
                         pos (1+ pos)
                         (owl--paren-depth-face owl--paren-depth-faces depth)
                         (+ 1000 depth))))))))))
        (cons 'jit-lock-bounds (cons start limit)))))))

(defun owl--paren-depth-disable ()
  "Turn off `owl-paren-depth-mode' in the current buffer, if it is on."
  (when (bound-and-true-p owl-paren-depth-mode)
    (owl-paren-depth-mode -1)))

;;;###autoload
(define-minor-mode owl-paren-depth-mode
  "Tint nested parenthesis expressions by depth in the current buffer.
Each group gets a faint background tint, and its brackets the same
color at full strength; the color cycles every eight depths.  See
`owl-highlight-paren-depths' and `owl-paren-depth-brackets'."
  :init-value nil
  (if owl-paren-depth-mode
      (progn
        (jit-lock-register #'owl--paren-depth-fontify t)
        (let ((windows (get-buffer-window-list nil nil t)))
          (if windows
              (dolist (window windows)
                (owl--paren-depth-fontify (window-start window)
                                          (window-end window t)))
            (owl--paren-depth-fontify (line-beginning-position)
                                      (line-end-position)))))
    (jit-lock-unregister #'owl--paren-depth-fontify)
    (owl--paren-depth-clear-region (point-min) (point-max))))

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
  (when owl-highlight-paren-depths
    (owl-paren-depth-mode 1))
  (add-hook 'change-major-mode-hook #'owl--paren-depth-disable nil t)
  (add-hook 'before-save-hook #'owl--format-before-save nil t)
  (setq-local imenu-generic-expression
              `((nil ,owl--definition-regexp 2))))

;;;###autoload
(add-to-list 'auto-mode-alist '("\\.owl\\'" . owl-mode))

(provide 'owl-mode)

;;; owl-mode.el ends here
